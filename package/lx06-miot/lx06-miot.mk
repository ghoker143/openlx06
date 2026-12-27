################################################################################
#
# lx06-miot
#
################################################################################

LX06_MIOT_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-miot/src
LX06_MIOT_SITE_METHOD = local
LX06_MIOT_DEPENDENCIES = alsa-lib cjson openssl

# config.c and net.c are shared with lx06-assistant
LX06_MIOT_COMMON = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-assistant/src
LX06_MIOT_BLE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-blegw/src
LX06_MIOT_SRCS = $(addprefix $(@D)/,miot.c cloud.c device.c devlist.c keys.c mina.c minareg.c https.c) $(LX06_MIOT_COMMON)/config.c $(LX06_MIOT_COMMON)/net.c

define LX06_MIOT_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -I$(LX06_MIOT_COMMON) $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-miot $(LX06_MIOT_SRCS) -lcjson -lasound -lssl -lcrypto
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra -I$(LX06_MIOT_COMMON) $(TARGET_LDFLAGS) \
		-I$(LX06_MIOT_BLE) -o $(@D)/lx06-oobe $(@D)/oobe.c $(@D)/ble_wifi.c $(LX06_MIOT_BLE)/hci.c $(LX06_MIOT_COMMON)/config.c -lcjson -lcrypto
endef

define LX06_MIOT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-miot $(TARGET_DIR)/usr/sbin/lx06-miot
	$(INSTALL) -D -m 0755 $(@D)/lx06-oobe $(TARGET_DIR)/usr/sbin/lx06-oobe
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-miot/S55miot $(TARGET_DIR)/etc/init.d/S55miot
	$(INSTALL) -D -m 0644 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-miot/miot.conf $(TARGET_DIR)/etc/lx06/miot.conf
endef

$(eval $(generic-package))
