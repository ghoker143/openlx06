################################################################################
#
# lx06-assistant
#
################################################################################

LX06_ASSISTANT_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/src
LX06_ASSISTANT_SITE_METHOD = local
LX06_ASSISTANT_DEPENDENCIES = alsa-lib cjson opus mpg123 openssl speexdsp libcurl

LX06_ASSISTANT_SRCS = assistant.c aivs.c ot.c wyoming.c openai.c ws.c net.c play.c config.c media_player.c oggopus.c

define LX06_ASSISTANT_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra $(TARGET_LDFLAGS) \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-o $(@D)/lx06-assistant $(addprefix $(@D)/,$(LX06_ASSISTANT_SRCS)) \
		-lcjson -lopus -lmpg123 -lspeexdsp -lasound -lssl -lcrypto -lcurl -lpthread -lm
endef

define LX06_ASSISTANT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-assistant $(TARGET_DIR)/usr/sbin/lx06-assistant
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/S70assistant \
		$(TARGET_DIR)/etc/init.d/S70assistant
	$(INSTALL) -D -m 0644 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/assistant.conf \
		$(TARGET_DIR)/etc/lx06/assistant.conf
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/hooks/on-state \
		$(TARGET_DIR)/etc/lx06-assistant/on-state
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/hooks/on-ready \
		$(TARGET_DIR)/etc/lx06-assistant/on-ready
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/hooks/on-nightmode \
		$(TARGET_DIR)/etc/lx06-assistant/on-nightmode
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/hooks/on-volume \
		$(TARGET_DIR)/etc/lx06-assistant/on-volume
	$(INSTALL) -D -m 0644 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/hooks/on-text.example \
		$(TARGET_DIR)/etc/lx06-assistant/on-text.example
endef

$(eval $(generic-package))
