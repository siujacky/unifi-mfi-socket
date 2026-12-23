#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Reproducible build script for OpenWrt GPL firmware for Ubiquiti mFi (AR9331) devices.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
export PATH="${ROOT_DIR}/.local-bin:${PATH}"

if [ ! -d "${ROOT_DIR}/openwrt" ]; then
	git clone --depth 1 --branch v25.12.6 https://github.com/openwrt/openwrt.git "${ROOT_DIR}/openwrt"
	cp -a "${ROOT_DIR}/openwrt-overlay/." "${ROOT_DIR}/openwrt/"
	git -C "${ROOT_DIR}/openwrt" apply "${ROOT_DIR}/openwrt-patches/openwrt-v25.12.6-mfi.patch"
fi

cd "${ROOT_DIR}/openwrt"

cat > .config << 'EOF'
CONFIG_TARGET_ath79=y
CONFIG_TARGET_ath79_tiny=y
CONFIG_TARGET_MULTI_PROFILE=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mpower-mini=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mpower=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mpower-pro-eu=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mpower-pro=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mfi-iwo2u=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mfi-iwd1u=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mport=y
CONFIG_TARGET_DEVICE_ath79_tiny_DEVICE_ubnt_mport-serial=y
CONFIG_TARGET_PER_DEVICE_ROOTFS=y
CONFIG_PACKAGE_uhttpd=y
CONFIG_PACKAGE_mfi-tools=y
CONFIG_PACKAGE_kmod-mfi-power=y
CONFIG_PACKAGE_kmod-mfi-analog=y
CONFIG_PACKAGE_kmod-mfi-gpio=y
CONFIG_PACKAGE_kmod-i2c-gpio=y
EOF

make defconfig
make -j"$(nproc)"
python3 "${ROOT_DIR}/verify-firmware.py"
