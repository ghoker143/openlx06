################################################################################
#
# lx06-bt
#
################################################################################

LX06_BT_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-bt/src
LX06_BT_SITE_METHOD = local
LX06_BT_DEPENDENCIES = cjson sbc fdk-aac
LX06_BT_COMMON = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/src

define LX06_BT_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -I$(LX06_BT_COMMON) $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-bt $(@D)/bt.c $(@D)/mgmt.c $(@D)/sdp.c $(@D)/avdtp.c $(@D)/avrcp.c $(@D)/a2dp.c $(@D)/keys.c \
		$(LX06_BT_COMMON)/config.c -lcjson -lsbc -lfdk-aac
endef

define LX06_BT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-bt $(TARGET_DIR)/usr/sbin/lx06-bt
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-bt/S59bt $(TARGET_DIR)/etc/init.d/S59bt
	$(INSTALL) -D -m 0644 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-bt/bt.conf $(TARGET_DIR)/etc/lx06/bt.conf
endef

$(eval $(generic-package))
