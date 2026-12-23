#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Mandatory pre-deployment verification gate for Ubiquiti mFi OpenWrt GPL firmware.
# Run this script BEFORE deploying any binary, CGI script, or firmware image to real hardware.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "${ROOT_DIR}"

TMP_DIR="$(mktemp -d -t mfi-predeploy-XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT

echo "=================================================================="
echo " [1/6] Checking openwrt-overlay/ vs openwrt/ source tree drift"
echo "=================================================================="
if [ -d "${ROOT_DIR}/openwrt" ]; then
	python3 - <<'PY'
import filecmp, os, sys
ov = "openwrt-overlay"
ow = "openwrt"
diffs = []
for dp, _, fns in os.walk(ov):
    for fn in fns:
        p1 = os.path.join(dp, fn)
        rel = os.path.relpath(p1, ov)
        p2 = os.path.join(ow, rel)
        if not os.path.exists(p2) or not filecmp.cmp(p1, p2, shallow=False):
            diffs.append(rel)
if diffs:
    print("[FAIL] Drift detected between openwrt-overlay/ and openwrt/:")
    for d in diffs:
        print("  -", d)
    print("Always edit openwrt-overlay/ (source of truth) and sync to openwrt/ via ./build.sh!")
    sys.exit(1)
print("[PASS] openwrt-overlay/ and openwrt/ are 100% in sync.")
PY
else
	echo "[SKIP] openwrt/ not cloned yet; checking openwrt-overlay/ directly."
fi

echo ""
echo "=================================================================="
echo " [2/6] Syntax checking all shell, CGI, init, and Python scripts"
echo "=================================================================="
for sh_file in \
	openwrt-overlay/package/mfi/mfi-tools/files/mfi-api.cgi \
	openwrt-overlay/package/mfi/mfi-tools/files/mfi-portal.cgi \
	openwrt-overlay/package/mfi/mfi-tools/files/mfi-netmgr.sh \
	openwrt-overlay/package/mfi/mfi-tools/files/mfid.init \
	openwrt-overlay/package/mfi/mfi-tools/files/mfi-mcalite.init \
	openwrt-overlay/package/mfi/mfi-tools/files/mfi-netmgr.init \
	openwrt-overlay/package/mfi/mfi-tools/files/99-mfi-defaults \
	openwrt-overlay/package/mfi/mfi-tools/files/95-mfi-netmgr.hotplug \
	audit-2026-12-17/tests/tz_cron.sh; do
	sh -n "${sh_file}"
	echo "[PASS] sh -n ${sh_file}"
done
if [ -f "openwrt/target/linux/ath79/tiny/base-files/etc/board.d/02_network" ]; then
	sh -n "openwrt/target/linux/ath79/tiny/base-files/etc/board.d/02_network"
	echo "[PASS] sh -n openwrt/target/linux/ath79/tiny/base-files/etc/board.d/02_network"
fi

for bash_file in build.sh audit-2026-12-17/deploy.sh audit-2026-12-17/tests/test_setup_ap_rule.sh; do
	bash -n "${bash_file}"
	echo "[PASS] bash -n ${bash_file}"
done

for py_file in \
	flash-mfi.py \
	verify-firmware.py \
	audit-2026-12-17/tftp_flash.py \
	audit-2026-12-17/tests/test_mfid_host.py \
	audit-2026-12-17/tests/api_blackbox.py \
	audit-2026-12-17/tests/fake_unifi_controller.py; do
	python3 -m py_compile "${py_file}"
	echo "[PASS] py_compile ${py_file}"
done

echo ""
echo "=================================================================="
echo " [3/6] Compiling C daemons & UniFi protocol with -Werror + ASan"
echo "=================================================================="
SRC_DIR="${ROOT_DIR}/openwrt-overlay/package/mfi/mfi-tools/src"
CFLAGS_STRICT="-std=c99 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"

gcc ${CFLAGS_STRICT} -o "${TMP_DIR}/mfid" "${SRC_DIR}/mfid.c"
echo "[PASS] Compiled mfid.c (-Werror -fsanitize=address,undefined)"

gcc ${CFLAGS_STRICT} -o "${TMP_DIR}/mfi-ctl" "${SRC_DIR}/mfi-ctl.c"
echo "[PASS] Compiled mfi-ctl.c (-Werror -fsanitize=address,undefined)"

gcc ${CFLAGS_STRICT} -o "${TMP_DIR}/mfi-mcalite" \
	"${SRC_DIR}/mfi-mcalite.c" "${SRC_DIR}/unifi_proto.c" "${SRC_DIR}/unifi_gcm.c"
echo "[PASS] Compiled mfi-mcalite.c + unifi_proto.c + unifi_gcm.c (-Werror -fsanitize=address,undefined)"

gcc ${CFLAGS_STRICT} -I"${SRC_DIR}" -o "${TMP_DIR}/test_unifi_payload" \
	"${ROOT_DIR}/audit-2026-12-17/tests/test_unifi_payload.c" \
	"${SRC_DIR}/unifi_proto.c" "${SRC_DIR}/unifi_gcm.c"

"${TMP_DIR}/test_unifi_payload" > "${TMP_DIR}/payloads.jsonl"
python3 - "${TMP_DIR}/payloads.jsonl" <<'PY'
import json, sys

lines = [json.loads(line) for line in open(sys.argv[1]) if line.strip()]
assert len(lines) == 2, f"Expected 2 JSON lines, got {len(lines)}"
up6, pdu = lines

assert up6["model"] == "UP6" and len(up6["outlet_table"]) == 8
assert pdu["model"] == "USPPDUP" and len(pdu["outlet_table"]) == 20

by_idx = {o["index"]: o for o in pdu["outlet_table"]}
for idx in list(range(1, 5)) + list(range(13, 21)):
    o = by_idx[idx]
    assert o["outlet_caps"] == 0, f"Disabled port {idx} must have outlet_caps=0, got {o}"
    assert o["relay_state"] is False, f"Disabled port {idx} must have relay_state=False, got {o}"

for idx in range(5, 13):
    o = by_idx[idx]
    assert o["outlet_caps"] == 3, f"Metered port {idx} must have outlet_caps=3, got {o}"
    assert "outlet_voltage" in o and "outlet_power" in o

ov_by_idx = {o["index"]: o for o in pdu["outlet_overrides"]}
assert len(ov_by_idx) == 20
for idx in list(range(1, 5)) + list(range(13, 21)):
    assert ov_by_idx[idx]["relay_state"] is False, f"Override on disabled port {idx} must be False"

print("[PASS] UP6 (8 outlets) & USPPDUP (20 outlets; 1-4 & 13-20 disabled) JSON verified.")
PY

echo ""
echo "=================================================================="
echo " [4/6] Running ASan/UBSan mfid + mfi-ctl hardware-owner host suite"
echo "=================================================================="
python3 "${ROOT_DIR}/audit-2026-12-17/tests/test_mfid_host.py"

echo ""
echo "=================================================================="
echo " [5/6] Running mfi-netmgr setup-AP 9-state truth-table suite"
echo "=================================================================="
bash "${ROOT_DIR}/audit-2026-12-17/tests/test_setup_ap_rule.sh"

echo ""
echo "=================================================================="
echo " [6/6] Verifying built firmware images (if present)"
echo "=================================================================="
CHECKED_IMAGES=0
if [ -d "${ROOT_DIR}/openwrt/bin/targets/ath79/tiny" ] && ls "${ROOT_DIR}/openwrt/bin/targets/ath79/tiny"/*-squashfs-factory.bin >/dev/null 2>&1; then
	python3 "${ROOT_DIR}/verify-firmware.py" "${ROOT_DIR}/openwrt/bin/targets/ath79/tiny"
	CHECKED_IMAGES=1
fi
if [ -d "${ROOT_DIR}/release" ] && ls "${ROOT_DIR}/release"/*-squashfs-factory.bin >/dev/null 2>&1; then
	python3 "${ROOT_DIR}/verify-firmware.py" "${ROOT_DIR}/release"
	for m in mpower-mini mpower mpower-pro-eu mpower-pro mfi-iwo2u mfi-iwd1u mport mport-serial; do
		python3 "${ROOT_DIR}/flash-mfi.py" --model "${m}" >/dev/null
		echo "[PASS] flash-mfi.py verified model '${m}'"
	done
	CHECKED_IMAGES=1
fi
if [ "${CHECKED_IMAGES}" -eq 0 ]; then
	echo "[SKIP] No built *.bin images on disk yet (run ./build.sh before flashing)."
fi

echo ""
echo "=================================================================="
echo " ALL PRE-DEPLOY CODE & IMAGE CHECKS PASSED (ZERO ERRORS)"
echo "=================================================================="
