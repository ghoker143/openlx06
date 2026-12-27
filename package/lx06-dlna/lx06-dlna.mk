################################################################################
#
# lx06-dlna
#
################################################################################

LX06_DLNA_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-dlna
LX06_DLNA_SITE_METHOD = local
LX06_DLNA_OVERRIDE_SRCDIR_RSYNC_EXCLUSIONS = --exclude=/target

LX06_DLNA_CARGO_ENV = $(LX06_CARGO_ENV)
LX06_DLNA_PRE_BUILD_HOOKS += LX06_CARGO_FETCH

define LX06_DLNA_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/target/$(RUSTC_TARGET_NAME)/release/lx06-dlna $(TARGET_DIR)/usr/sbin/lx06-dlna
	$(INSTALL) -D -m 0755 $(@D)/S72dlna $(TARGET_DIR)/etc/init.d/S72dlna
endef

$(eval $(cargo-package))
