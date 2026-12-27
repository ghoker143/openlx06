################################################################################
#
# lx06-ir
#
################################################################################

LX06_IR_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-ir/src
LX06_IR_SITE_METHOD = local
LX06_IR_DEPENDENCIES = cjson

LX06_IR_SRCS = ir.c ircode.c

define LX06_IR_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Wall -Wextra $(TARGET_LDFLAGS) -o $(@D)/lx06-ir $(addprefix $(@D)/,$(LX06_IR_SRCS)) -lcjson
endef

define LX06_IR_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/lx06-ir $(TARGET_DIR)/usr/sbin/lx06-ir
	$(INSTALL) -D -m 0755 $(BR2_EXTERNAL_LX06_PATH)/package/lx06-ir/S57ir $(TARGET_DIR)/etc/init.d/S57ir
endef

$(eval $(generic-package))
