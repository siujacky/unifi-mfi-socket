# SPDX-License-Identifier: GPL-2.0-or-later
#
# OpenWrt GPL driver package for Ubiquiti mFi power & dimmer hardware
# (Prolific PL7223 SPI energy meters + Microchip PIC18F25K22 I2C dimmer).

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=mfi-power
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define KernelPackage/mfi-power
  SUBMENU:=Other modules
  TITLE:=Ubiquiti mFi PL7223/PIC18F25K22 power & relay driver
  DEPENDS:=@TARGET_ath79 +kmod-i2c-core
  FILES:=$(PKG_BUILD_DIR)/mfi-power.ko
  AUTOLOAD:=$(call AutoLoad,60,mfi-power)
endef

define KernelPackage/mfi-power/description
  Clean-room GPL-2.0-or-later Linux driver for Ubiquiti mFi mPower
  (P1U, P1E, P3U, P3E, P6E, P8U), In-Wall Outlet (IWO2U), and In-Wall
  Dimmer (IWD1U) hardware. Supports Prolific PL7223 SPI metering/relay
  ICs (including 74HC138 chip-select multiplexing and latching relays)
  and the Microchip PIC18F25K22 I2C dimmer microcontroller.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,mfi-power))
