################################################################################
#
# lx06-nearest
#
################################################################################

LX06_NEAREST_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-nearest/src
LX06_NEAREST_SITE_METHOD = local
LX06_NEAREST_DEPENDENCIES = enet

define LX06_NEAREST_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -std=gnu11 -Wall -Wextra $(TARGET_LDFLAGS) \
		-o $(@D)/lx06-nearest $(@D)/nearest.c $(@D)/powersave.c -lenet
endef

define LX06_NEAREST_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-nearest $(TARGET_DIR)/usr/sbin/lx06-nearest
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-nearest/S61nearest \
		$(TARGET_DIR)/etc/init.d/S61nearest
endef

$(eval $(generic-package))
