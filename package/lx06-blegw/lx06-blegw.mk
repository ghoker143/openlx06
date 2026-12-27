################################################################################
#
# lx06-blegw
#
################################################################################

LX06_BLEGW_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-blegw/src
LX06_BLEGW_SITE_METHOD = local
LX06_BLEGW_DEPENDENCIES = cjson openssl

LX06_BLEGW_SRCS = blegw.c gw.c beacon.c mesh.c hci.c meshcrypto.c discovery.c pb_adv.c prov.c rdt.c

define LX06_BLEGW_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-blegw $(addprefix $(@D)/,$(LX06_BLEGW_SRCS)) -lcjson -lcrypto
endef

define LX06_BLEGW_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-blegw $(TARGET_DIR)/usr/sbin/lx06-blegw
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-blegw/S56blegw $(TARGET_DIR)/etc/init.d/S56blegw
endef

$(eval $(generic-package))
