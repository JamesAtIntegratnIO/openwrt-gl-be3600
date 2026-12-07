#
# slate-panel: travel-router panel for the GL.iNet Slate 7 (GL-BE3600) side
# screen: tunnel/uplink status, and behind a PIN a tunnel switch and a Wi-Fi
# join QR code. Fonts: scripts/travel/gen-panel-font.py.
#

include $(TOPDIR)/rules.mk

PKG_NAME:=slate-panel
PKG_RELEASE:=3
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
  Shows tunnel state, uplink and client count on the Slate 7's 284x76 touch
  screen. After a PIN (/etc/slate-panel.pin) it offers a one-tap home tunnel
  switch (/usr/bin/home-tunnel) and a QR code to join the private Wi-Fi.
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
		$(PKG_BUILD_DIR)/slate-panel.c $(TARGET_LDFLAGS)
endef

define Package/slate-panel/install
	$(INSTALL_DIR) $(1)/usr/bin $(1)/usr/libexec $(1)/etc/init.d $(1)/etc/config
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/slate-panel $(1)/usr/bin/
	$(INSTALL_BIN) ./files/slate-panel-status $(1)/usr/libexec/
	$(INSTALL_BIN) ./files/slate-panel-uplink $(1)/usr/libexec/
	$(INSTALL_BIN) ./files/slate-panel-portal $(1)/usr/libexec/
	$(INSTALL_BIN) ./files/slate-panel.init $(1)/etc/init.d/slate-panel
	$(INSTALL_CONF) ./files/slate-panel.config $(1)/etc/config/slate-panel
endef

$(eval $(call BuildPackage,slate-panel))
