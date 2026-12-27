################################################################################
#
# lx06-admin
#
################################################################################

LX06_ADMIN_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-admin
LX06_ADMIN_SITE_METHOD = local
LX06_ADMIN_OVERRIDE_SRCDIR_RSYNC_EXCLUSIONS = --exclude=/target

define LX06_ADMIN_USERS
	lx-admin 613 lx-admin 613 * - - - LX06 web page
endef

LX06_ADMIN_CARGO_ENV = $(LX06_CARGO_ENV)
LX06_ADMIN_PRE_BUILD_HOOKS += LX06_CARGO_FETCH

define LX06_ADMIN_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/target/$(RUSTC_TARGET_NAME)/release/lx06-admin $(TARGET_DIR)/usr/sbin/lx06-admin
	$(INSTALL) -D -m 0755 $(@D)/S73admin $(TARGET_DIR)/etc/init.d/S73admin
	$(INSTALL) -D -m 0644 $(@D)/admin.example.toml $(TARGET_DIR)/etc/lx06/admin.example.toml
endef

$(eval $(cargo-package))
