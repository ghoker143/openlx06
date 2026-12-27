################################################################################
#
# lx06-sound
#
################################################################################

LX06_SOUND_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-sound/src
LX06_SOUND_SITE_METHOD = local
LX06_SOUND_DEPENDENCIES = alsa-lib cjson opus speexdsp
LX06_SOUND_COMMON = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/src

define LX06_SOUND_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -I$(LX06_SOUND_COMMON) $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-sound $(@D)/sound.c -lcjson -lspeexdsp -lasound -lm
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -I$(LX06_SOUND_COMMON) $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-play $(@D)/lx06-play.c $(LX06_SOUND_COMMON)/oggopus.c -lopus
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-aux $(@D)/lx06-aux.c -lasound
endef

define LX06_SOUND_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-sound $(TARGET_DIR)/usr/sbin/lx06-sound
	$(INSTALL) -D -m 0755 $(@D)/lx06-play $(TARGET_DIR)/usr/bin/lx06-play
	$(INSTALL) -D -m 0755 $(@D)/lx06-aux $(TARGET_DIR)/usr/sbin/lx06-aux
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-sound/S53aux \
		$(TARGET_DIR)/etc/init.d/S53aux
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-sound/S52sound \
		$(TARGET_DIR)/etc/init.d/S52sound
endef

$(eval $(generic-package))
