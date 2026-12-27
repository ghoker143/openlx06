include $(sort $(wildcard $(BR2_EXTERNAL_LX06_PATH)/package/*/*.mk))

LX06_BOARD_DIR = $(BR2_EXTERNAL_LX06_PATH)/board/lx06
LX06_VENDOR_DIR = $(BR2_EXTERNAL_LX06_PATH)/vendor

################################################################################
# TF-A: the constants that decrypt the factory keys (MAC addresses, Mi Home
# identity), from the factory BL31. Not redistributable, see tools/extract-vendor.py.
################################################################################

define LX06_TFA_CHECK_KDF
	@test -s $(LX06_VENDOR_DIR)/storage-kdf.hex || \
		{ echo "missing vendor/storage-kdf.hex, run tools/extract-vendor.py"; exit 1; }
endef
ARM_TRUSTED_FIRMWARE_PRE_BUILD_HOOKS += LX06_TFA_CHECK_KDF
ARM_TRUSTED_FIRMWARE_MAKE_OPTS += AML_STORAGE_KDF=$(shell cat $(LX06_VENDOR_DIR)/storage-kdf.hex 2>/dev/null)

################################################################################
# U-Boot takes the device tree of the kernel (CONFIG_OF_UPSTREAM) and its
# environment (CONFIG_ENV_SOURCE_FILE) from its own tree. Buildroot has options
# for neither.
################################################################################

define LX06_UBOOT_COPY_BOARD
	cp -f $(LX06_BOARD_DIR)/dts/amlogic/*.dts $(@D)/dts/upstream/src/arm64/amlogic/
	cp -f $(LX06_BOARD_DIR)/uboot/*-u-boot.dtsi $(@D)/arch/arm/dts/
	cp -f $(LX06_BOARD_DIR)/uboot/lx06.env $(@D)/board/amlogic/s400/
endef
UBOOT_PRE_BUILD_HOOKS += LX06_UBOOT_COPY_BOARD

################################################################################
# Linux: files built into the kernel. The boot configuration
# (CONFIG_BOOT_CONFIG_EMBED_FILE), and the firmware of drivers that probe before
# the rootfs is mounted (CONFIG_EXTRA_FIRMWARE). cfg80211 reads regulatory.db
# once and never again. Two files are the factory ones, from vendor/: the board
# configuration of the Bluetooth chip and the DSP program of the amplifier.
################################################################################

LX06_LINUX_FIRMWARE = \
	$(LINUX_FIRMWARE_DIR)/rtw88/rtw8821c_fw.bin:rtw88 \
	$(LINUX_FIRMWARE_DIR)/rtl_bt/rtl8821cs_fw.bin:rtl_bt \
	$(LX06_VENDOR_DIR)/rtl8821cs_config.bin:rtl_bt \
	$(WIRELESS_REGDB_DIR)/regulatory.db:. \
	$(WIRELESS_REGDB_DIR)/regulatory.db.p7s:. \
	$(LX06_VENDOR_DIR)/tas5805m_dsp_lx06.bin:.

LINUX_DEPENDENCIES += linux-firmware wireless-regdb
define LX06_LINUX_COPY_BUILTIN
	cp -f $(LX06_BOARD_DIR)/linux/lx06.bconf $(@D)/lx06.bconf
	rm -rf $(@D)/lx06-firmware
	$(foreach f,$(LX06_LINUX_FIRMWARE), \
		$(INSTALL) -D -m 0644 -t $(@D)/lx06-firmware/$(lastword $(subst :, ,$(f))) $(firstword $(subst :, ,$(f)))
	)
endef
LINUX_PRE_BUILD_HOOKS += LX06_LINUX_COPY_BUILTIN

################################################################################
# wpa_supplicant: Buildroot's WPA3 and access point options bring more than the
# speaker uses. Only WPA3-Personal (SAE) and the open setup access point stay.
################################################################################

LX06_WPA_SUPPLICANT_UNUSED = \
	CONFIG_DPP CONFIG_OWE CONFIG_P2P CONFIG_SAE_PK CONFIG_SUITEB \
	CONFIG_SUITEB192 CONFIG_TDLS
WPA_SUPPLICANT_CONFIG_ENABLE := $(filter-out $(LX06_WPA_SUPPLICANT_UNUSED),$(WPA_SUPPLICANT_CONFIG_ENABLE)) CONFIG_SAE
WPA_SUPPLICANT_CONFIG_DISABLE += $(LX06_WPA_SUPPLICANT_UNUSED)

################################################################################
# Rust packages in this tree: local sources skip the download step in which
# Buildroot vendors the crates. Get them into the download directory instead,
# checked against Cargo.lock; the build itself runs offline.
#
# Buildroot tells rustc the architecture but not the CPU. With it the AES, SHA
# and CRC32 instructions are used without a check at run time.
################################################################################

LX06_CARGO_ENV = \
	CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1 \
	CARGO_PROFILE_RELEASE_LTO=true \
	CARGO_TARGET_$(call UPPERCASE,$(RUSTC_TARGET_NAME))_RUSTFLAGS="-Ctarget-cpu=$(GCC_TARGET_CPU)"
define LX06_CARGO_FETCH
	cd $(@D) && $(TARGET_MAKE_ENV) $(PKG_CARGO_ENV) \
		cargo fetch --locked --target $(RUSTC_TARGET_NAME)
endef
