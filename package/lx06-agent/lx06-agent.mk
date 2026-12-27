################################################################################
#
# lx06-agent
#
################################################################################

LX06_AGENT_SITE = $(BR2_EXTERNAL_LX06_PATH)/package/lx06-agent
LX06_AGENT_SITE_METHOD = local
LX06_AGENT_OVERRIDE_SRCDIR_RSYNC_EXCLUSIONS = --exclude=/target

# the uid is AGENT_UID in backend.h of lx06-assistant
define LX06_AGENT_USERS
	lx-agent 612 lx-agent 612 * - - - LX06 agent
endef

LX06_AGENT_CARGO_ENV = $(LX06_CARGO_ENV)
LX06_AGENT_PRE_BUILD_HOOKS += LX06_CARGO_FETCH

define LX06_AGENT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/target/$(RUSTC_TARGET_NAME)/release/lx06-agent $(TARGET_DIR)/usr/sbin/lx06-agent
	$(INSTALL) -D -m 0755 $(@D)/S71agent $(TARGET_DIR)/etc/init.d/S71agent
	$(INSTALL) -D -m 0644 $(@D)/agent.example.toml $(TARGET_DIR)/etc/lx06/agent.example.toml
endef

$(eval $(cargo-package))
