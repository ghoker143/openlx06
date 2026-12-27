################################################################################
#
# lx06-scp
#
################################################################################

# Zephyr application for the SCP: upstream plus our board. Zephyr, CMSIS and the compiler
# are the versions the firmware on the board was tested with.

LX06_SCP_VERSION = 9d0bd55028f4e475d5a9e96d8e3400ceb1ce0f19
LX06_SCP_SITE = $(call github,jbrun3t,amlogic-scp-zephyr,$(LX06_SCP_VERSION))
LX06_SCP_LICENSE = Apache-2.0
LX06_SCP_INSTALL_TARGET = NO
LX06_SCP_INSTALL_IMAGES = YES
LX06_SCP_DEPENDENCIES = host-ninja host-dtc host-python3 host-python-pyyaml host-python-pyelftools host-python-packaging

LX06_SCP_ZEPHYR = 4.5.0
LX06_SCP_CMSIS = 1c1840af7a7e757d6e2fec3ddb0e5ce0dfcc93c8
LX06_SCP_SDK = 1.0.1
LX06_SCP_SDK_URL = https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$(LX06_SCP_SDK)
LX06_SCP_EXTRA_DOWNLOADS = \
	$(call github,zephyrproject-rtos,zephyr,v$(LX06_SCP_ZEPHYR))/zephyr-$(LX06_SCP_ZEPHYR).tar.gz \
	$(call github,zephyrproject-rtos,CMSIS_6,$(LX06_SCP_CMSIS))/cmsis_6-$(LX06_SCP_CMSIS).tar.gz \
	$(LX06_SCP_SDK_URL)/zephyr-sdk-$(LX06_SCP_SDK)_linux-x86_64_minimal.tar.xz \
	$(LX06_SCP_SDK_URL)/toolchain_gnu_linux-x86_64_arm-zephyr-eabi.tar.xz

# work/{zephyr,cmsis_6,sdk}
define LX06_SCP_EXTRACT_ZEPHYR
	mkdir -p $(@D)/work/zephyr $(@D)/work/cmsis_6 $(@D)/work/sdk/gnu
	tar -xf $(LX06_SCP_DL_DIR)/zephyr-$(LX06_SCP_ZEPHYR).tar.gz -C $(@D)/work/zephyr --strip-components=1 \
		--exclude='zephyr-*/doc' --exclude='zephyr-*/tests' --exclude='zephyr-*/samples'
	tar -xf $(LX06_SCP_DL_DIR)/cmsis_6-$(LX06_SCP_CMSIS).tar.gz -C $(@D)/work/cmsis_6 --strip-components=1
	tar -xf $(LX06_SCP_DL_DIR)/zephyr-sdk-$(LX06_SCP_SDK)_linux-x86_64_minimal.tar.xz -C $(@D)/work/sdk --strip-components=1
	tar -xf $(LX06_SCP_DL_DIR)/toolchain_gnu_linux-x86_64_arm-zephyr-eabi.tar.xz -C $(@D)/work/sdk/gnu
endef
LX06_SCP_POST_EXTRACT_HOOKS += LX06_SCP_EXTRACT_ZEPHYR

# PYTHONPATH: python/jsonschema stands in for the real one, which needs a Rust toolchain in Buildroot
LX06_SCP_ENV = $(HOST_MAKE_ENV) ZEPHYR_BASE=$(@D)/work/zephyr ZEPHYR_TOOLCHAIN_VARIANT=zephyr \
	ZEPHYR_SDK_INSTALL_DIR=$(@D)/work/sdk PYTHONPATH=$(BR2_EXTERNAL_LX06_PATH)/package/lx06-scp/python \
	PYTHONDONTWRITEBYTECODE=1

define LX06_SCP_BUILD_CMDS
	$(LX06_SCP_ENV) $(BR2_CMAKE) -S $(@D)/app -B $(@D)/build -GNinja -DBOARD=lx06/axg/m3 \
		-DCMAKE_MAKE_PROGRAM=$(HOST_DIR)/bin/ninja -DPython3_EXECUTABLE=$(HOST_DIR)/bin/python3 \
		-DZEPHYR_MODULES=$(@D)/work/cmsis_6 -DEXTRA_ZEPHYR_MODULES=$(@D) -DUSER_CACHE_DIR=$(@D)/work/cache
	$(LX06_SCP_ENV) $(HOST_DIR)/bin/ninja -C $(@D)/build
endef

define LX06_SCP_INSTALL_IMAGES_CMDS
	$(INSTALL) -D -m 0644 $(@D)/build/zephyr/zephyr.bin $(BINARIES_DIR)/lx06-scp.bin
endef

$(eval $(generic-package))
