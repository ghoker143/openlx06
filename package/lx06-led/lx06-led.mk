################################################################################
#
# lx06-led
#
################################################################################

LX06_LED_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-led/src
LX06_LED_SITE_METHOD = local

define LX06_LED_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra $(TARGET_LDFLAGS) -o $(@D)/lx06-led $(@D)/led.c -lm
endef

define LX06_LED_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-led $(TARGET_DIR)/usr/bin/lx06-led
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-led/S05led $(TARGET_DIR)/etc/init.d/S05led
endef

$(eval $(generic-package))
