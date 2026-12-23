# SPDX-License-Identifier: GPL-2.0-or-later
#
# OpenWrt GPL userspace suite for Ubiquiti mFi hardware.

include $(TOPDIR)/rules.mk

PKG_NAME:=mfi-tools
PKG_VERSION:=1.0.0
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define Package/mfi-tools
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Ubiquiti mFi open-source GPL daemon, CLI, REST API, and Web UI
  DEPENDS:=+libpthread +umdns
endef

define Package/mfi-tools/description
  Clean-room GPL-2.0-or-later replacement for Ubiquiti mFi proprietary
  userspace (mcad, ubntbox, web UI). Provides mfi-ctl CLI, mfid telemetry
  and safety daemon, UCI configuration, HTTP JSON REST API, and a local
  standalone Web Dashboard served via uhttpd.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS) -Wall -Wextra -O2" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/mfi-tools/conffiles
/etc/config/mfi
/etc/mfi/mcalite.state
/etc/mfi/outlet_names.conf
/etc/mfi/outlet_defaults.conf
/etc/mfi/outlet_state.dat
/etc/mfi/energy
endef

define Package/mfi-tools/install
	$(INSTALL_DIR) $(1)/usr/bin $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/config $(1)/etc/uci-defaults $(1)/etc/hotplug.d/iface
	$(INSTALL_DIR) $(1)/www/cgi-bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/mfi-ctl $(1)/usr/bin/mfi-ctl
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/mfid $(1)/usr/sbin/mfid
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/mfi-mcalite $(1)/usr/sbin/mfi-mcalite
	$(INSTALL_BIN) ./files/mfi-netmgr.sh $(1)/usr/sbin/mfi-netmgr
	$(INSTALL_BIN) ./files/mfid.init $(1)/etc/init.d/mfid
	$(INSTALL_BIN) ./files/mfi-mcalite.init $(1)/etc/init.d/mfi-mcalite
	$(INSTALL_BIN) ./files/mfi-netmgr.init $(1)/etc/init.d/mfi-netmgr
	$(INSTALL_CONF) ./files/mfi.config $(1)/etc/config/mfi
	$(INSTALL_BIN) ./files/99-mfi-defaults $(1)/etc/uci-defaults/99-mfi-defaults
	$(INSTALL_DATA) ./files/95-mfi-netmgr.hotplug $(1)/etc/hotplug.d/iface/95-mfi-netmgr
	$(INSTALL_DIR) $(1)/etc/umdns
	$(INSTALL_DATA) ./files/mfi-umdns.json $(1)/etc/umdns/mfi.json
	$(INSTALL_BIN) ./files/mfi-api.cgi $(1)/www/cgi-bin/mfi-api
	$(INSTALL_BIN) ./files/mfi-portal.cgi $(1)/www/cgi-bin/mfi-portal
	$(INSTALL_DATA) ./files/index.html $(1)/www/index.html
endef

$(eval $(call BuildPackage,mfi-tools))
