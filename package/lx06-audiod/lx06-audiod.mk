################################################################################
#
# lx06-audiod
#
################################################################################

LX06_AUDIOD_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-audiod/src
LX06_AUDIOD_SITE_METHOD = local
LX06_AUDIOD_DEPENDENCIES = alsa-lib cjson

# These let GCC vectorise more loops. Finite-math stays off: the wake-word decoder uses INFINITY.
LX06_AUDIOD_CFLAGS = $(TARGET_CFLAGS) -O3 -Wall -Wextra -fno-math-errno -fno-trapping-math

define LX06_AUDIOD_BUILD_CMDS
	$(TARGET_CC) $(LX06_AUDIOD_CFLAGS) $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-wakeword $(addprefix $(@D)/,rice.c dsp.c wakeword.c) -lm
	$(TARGET_CC) $(LX06_AUDIOD_CFLAGS) $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-audiod $(addprefix $(@D)/,audiod.c afe.c aec.c dnnvad.c rice.c dsp.c) -lasound -lcjson -lm
endef

# The stock models (vendor/, tools/extract-wakeup.py) are not in the image: 2.8 MB, incompressible, and stored once
# per root slot. They live in /data/lx06/models on the device (see S60audiod).

define LX06_AUDIOD_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-wakeword $(TARGET_DIR)/usr/bin/lx06-wakeword
	$(INSTALL) -D -m 0755 $(@D)/lx06-audiod $(TARGET_DIR)/usr/sbin/lx06-audiod
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-audiod/S60audiod \
		$(TARGET_DIR)/etc/init.d/S60audiod
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-audiod/event-hook \
		$(TARGET_DIR)/etc/lx06-audiod/event-hook
endef

$(eval $(generic-package))
