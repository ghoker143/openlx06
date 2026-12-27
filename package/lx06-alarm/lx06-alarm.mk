################################################################################
#
# lx06-alarm
#
################################################################################

LX06_ALARM_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-alarm/src
LX06_ALARM_SITE_METHOD = local
LX06_ALARM_DEPENDENCIES = cjson opus mpg123 openssl libcurl
LX06_ALARM_COMMON = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/src

define LX06_ALARM_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -I$(LX06_ALARM_COMMON) $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-alarm $(@D)/alarm.c $(@D)/resource.c $(@D)/report.c \
		$(addprefix $(LX06_ALARM_COMMON)/,config.c aivs.c wyoming.c openai.c net.c ws.c oggopus.c) \
		-lcjson -lopus -lmpg123 -lcurl -lssl -lcrypto -lpthread -lm
endef

define LX06_ALARM_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-alarm $(TARGET_DIR)/usr/sbin/lx06-alarm
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-alarm/S58alarm \
		$(TARGET_DIR)/etc/init.d/S58alarm
endef

$(eval $(generic-package))
