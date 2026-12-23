# SPDX-License-Identifier: GPL-2.0-or-later
#
# OpenWrt GPL driver package for Ubiquiti mFi mPort (M2M) MCP3424 ADC.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=mfi-analog
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define KernelPackage/mfi-analog
  SUBMENU:=Other modules
  TITLE:=Ubiquiti mFi mPort MCP3424 18-bit I2C ADC driver
  DEPENDS:=@TARGET_ath79 +kmod-i2c-core
  FILES:=$(PKG_BUILD_DIR)/mfi-analog.ko
  AUTOLOAD:=$(call AutoLoad,61,mfi-analog)
endef

define KernelPackage/mfi-analog/description
  Clean-room GPL-2.0-or-later Linux driver for the Microchip MCP3424
  4-channel 18-bit Delta-Sigma I2C ADC used on the Ubiquiti mFi mPort
  (M2M) sensor hub. Exposes /proc/analog/* compatible with mFi tools.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,mfi-analog))
