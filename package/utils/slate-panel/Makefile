#
# slate-panel: travel-router panel for the GL.iNet Slate 7 (GL-BE3600) side
# screen: swipeable cards (overview, tunnel, uplink, Wi-Fi QR, blocking,
# devices, system), a PIN for anything that changes the router, the side
# switch, and a boot splash. Fonts: scripts/travel/gen-panel-font.py, logos:
# scripts/travel/gen-panel-logo.py.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=slate-panel
PKG_RELEASE:=5
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define Package/slate-panel
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Travel-router status/QR/PIN panel for the GL.iNet Slate 7 side screen
  DEPENDS:=@TARGET_qualcommbe_ipq53xx
  CONFLICTS:=slate-spinner
endef

define Package/slate-panel/description
  Swipeable cards on the Slate 7's 284x76 touch screen: overview (clock,
  speeds, CPU, links), home tunnel, uplink and network list, Wi-Fi join QR
  codes, adblock and banIP, devices and system. Changes and secrets sit
  behind a PIN (/etc/slate-panel.pin). Also handles the side slide switch
  and draws a boot splash.
endef

define Package/slate-panel/conffiles
/etc/config/slate-panel
/etc/slate-panel.pin
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -Wall -Wextra \
		-o $(PKG_BUILD_DIR)/slate-panel \
		$(PKG_BUILD_DIR)/slate-panel.c $(TARGET_LDFLAGS) -lm
endef

define Package/slate-panel/install
	$(INSTALL_DIR) $(1)/usr/bin $(1)/usr/libexec $(1)/etc/init.d $(1)/etc/config \
		$(1)/etc/rc.button $(1)/lib/preinit $(1)/etc/hotplug.d/ntp
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/slate-panel $(1)/usr/bin/
	$(INSTALL_BIN) ./files/slate-panel-status $(1)/usr/libexec/
	$(INSTALL_BIN) ./files/slate-panel-uplink $(1)/usr/libexec/
	$(INSTALL_BIN) ./files/slate-panel-portal $(1)/usr/libexec/
	$(INSTALL_BIN) ./files/slate-panel.init $(1)/etc/init.d/slate-panel
	$(INSTALL_CONF) ./files/slate-panel.config $(1)/etc/config/slate-panel
	$(INSTALL_BIN) ./files/slate-panel.button $(1)/etc/rc.button/BTN_0
	$(INSTALL_DATA) ./files/slate-panel.preinit $(1)/lib/preinit/05_slate_panel_splash
	$(INSTALL_DATA) ./files/slate-panel.ntp $(1)/etc/hotplug.d/ntp/50-slate-panel
endef

$(eval $(call BuildPackage,slate-panel))
