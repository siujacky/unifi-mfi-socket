# SPDX-License-Identifier: GPL-2.0-or-later
#
# OpenWrt GPL driver package for Ubiquiti mFi mPort (M2M) shift-register I/O
# and mPort Serial (M2S) RS232/RS485 transceiver GPIO control.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=mfi-gpio
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define KernelPackage/mfi-gpio
  SUBMENU:=Other modules
  TITLE:=Ubiquiti mFi mPort/mPort-Serial shift-register & GPIO driver
  DEPENDS:=@TARGET_ath79
  FILES:=$(PKG_BUILD_DIR)/mfi-gpio.ko
  AUTOLOAD:=$(call AutoLoad,62,mfi-gpio)
endef

define KernelPackage/mfi-gpio/description
  Clean-room GPL-2.0-or-later Linux driver for the Ubiquiti mFi mPort (M2M)
  24-bit 74HC595 shift register (0V/5V/12V/24V sensor outputs, port power,
  and status LEDs), 5 digital inputs/counters, and mPort Serial (M2S)
  RS232/RS485 transceiver mode control.
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,mfi-gpio))
