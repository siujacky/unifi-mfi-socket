#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Zero-dependency cross-platform TFTP flasher for Ubiquiti mFi devices (Linux / macOS / Windows).

Validates the UBNT/OPEN factory image header, flash offsets, and all CRC32 checksums before
transferring a single byte, then waits for U-Boot TFTP recovery mode at 192.168.1.20:69 and
streams the firmware in binary (octet) mode with live progress.

Examples:
  # Dry-run image verification only (no network traffic):
  python3 flash-mfi.py release/openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin

  # Wait for strip in TFTP recovery mode (192.168.1.20) and flash:
  python3 flash-mfi.py release/openwrt-25.12.6-ath79-tiny-ubnt_mpower-pro-squashfs-factory.bin --send

  # Or pick by model name from ./release (or ./openwrt/bin/targets/ath79/tiny):
  python3 flash-mfi.py --model mpower-pro --send
"""
import argparse
import glob
import os
import socket
import struct
import sys
import time
import zlib

RECOVERY_IP = "192.168.1.20"
RECOVERY_PORT = 69

KNOWN_MODELS = {
    "mpower-mini":   "mPower Mini (1-Outlet US/EU, P1U/P1E)",
    "mpower":        "mPower 3-Port Power Strip (US/EU, P3U/P3E)",
    "mpower-pro-eu": "mPower Pro 6-Port Power Strip (EU, P6E)",
    "mpower-pro":    "mPower Pro 8-Port Power Strip (US, P8U)",
    "mfi-iwo2u":     "mFi In-Wall Dual Outlet (IWO2U)",
    "mfi-iwd1u":     "mFi In-Wall Dimmer Switch (IWD1U)",
    "mport":         "mPort Sensor Hub (M2M)",
    "mport-serial":  "mPort Serial RS232/RS485 Bridge (M2S)",
}


def verify_factory_image(path: str) -> tuple[bool, str, bytes]:
    with open(path, "rb") as f:
        data = f.read()
    base = os.path.basename(path)

    if "-sysupgrade.bin" in base or data[:4] == b"\x27\x05\x19\x56":
        factory_hint = path.replace("-sysupgrade.bin", "-factory.bin")
        return False, (
            f"'{base}' is an OpenWrt sysupgrade image (for upgrading via the Web UI).\n"
            f"  For U-Boot TFTP recovery, use the *-factory.bin image instead:\n"
            f"  {factory_hint}"
        ), b""

    if len(data) < 280:
        return False, f"Image too small ({len(data)} bytes)", b""

    magic, version, hdr_crc, _ = struct.unpack(">4s256sII", data[:268])
    if magic not in (b"UBNT", b"OPEN"):
        return False, f"Invalid header magic {magic!r} (expected UBNT or OPEN)", b""

    ver_str = version.rstrip(b"\x00").decode(errors="replace")
    if "MF.ar933x" not in ver_str:
        return False, (
            f"Refused non-mFi firmware header '{ver_str}'.\n"
            f"  Only MF.ar933x factory images are safe for Ubiquiti mFi AR9331 hardware."
        ), b""

    calc_hdr = zlib.crc32(data[:260]) & 0xFFFFFFFF
    if calc_hdr != hdr_crc:
        return False, f"Header CRC32 mismatch (0x{hdr_crc:08x} != 0x{calc_hdr:08x})", b""

    off = 268
    parts = {}
    while off < len(data):
        tag = data[off:off + 4]
        if tag == b"PART":
            _, p_name, _, _, p_base, _, p_dsz, p_psz = struct.unpack(">4s16s16sIIIII", data[off:off + 56])
            name = p_name.rstrip(b"\x00").decode(errors="replace")
            ds, de = off + 56, off + 56 + p_dsz
            p_crc, _ = struct.unpack(">II", data[de:de + 8])
            if (zlib.crc32(data[off:de]) & 0xFFFFFFFF) != p_crc:
                return False, f"PART '{name}' CRC32 mismatch", b""
            if p_dsz > p_psz:
                return False, f"PART '{name}' exceeds partition size ({p_dsz} > {p_psz})", b""
            parts[name] = (p_base, p_dsz, p_psz, data[ds:de])
            off = de + 8
        elif tag == b"END.":
            end_crc, _ = struct.unpack(">II", data[off + 4:off + 12])
            if (zlib.crc32(data[:off]) & 0xFFFFFFFF) != end_crc:
                return False, "Global END. CRC32 mismatch", b""
            off += 12
            if off != len(data):
                return False, f"Unexpected {len(data) - off} trailing bytes", b""
        else:
            return False, f"Corrupted container tag {tag!r} at 0x{off:x}", b""

    if "kernel" not in parts or "rootfs" not in parts:
        return False, "Missing 'kernel' or 'rootfs' partition in factory container", b""
    if parts["kernel"][0] != 0x9F050000 or parts["rootfs"][0] != 0x9F150000:
        return False, "Flash base addresses do not match Ubiquiti mFi 8 MB NOR map", b""

    combined = parts["kernel"][3] + parts["rootfs"][3]
    ih_magic, ih_hcrc, _, ih_size, _, _, ih_dcrc = struct.unpack(">7I", combined[:28])
    if ih_magic != 0x27051956:
        return False, "Invalid inner MIPS uImage magic", b""
    hdr_copy = bytearray(combined[:64])
    hdr_copy[4:8] = b"\x00\x00\x00\x00"
    if (zlib.crc32(hdr_copy) & 0xFFFFFFFF) != ih_hcrc:
        return False, "Inner uImage header CRC32 mismatch", b""
    if (zlib.crc32(combined[64:64 + ih_size]) & 0xFFFFFFFF) != ih_dcrc:
        return False, "Inner uImage kernel data CRC32 mismatch", b""
    if combined.find(b"hsqs", 64 + ih_size) < 0:
        return False, "SquashFS rootfs signature ('hsqs') not found", b""

    matched_desc = "Ubiquiti mFi AR9331"
    for slug in sorted(KNOWN_MODELS, key=len, reverse=True):
        if f"ubnt_{slug}-squashfs-factory" in base:
            matched_desc = f"{KNOWN_MODELS[slug]} [ubnt_{slug}]"
            break

    summary = (
        f"Verified OK: {base}\n"
        f"  Target Board : {matched_desc}\n"
        f"  Image Header : {magic.decode()} {ver_str}\n"
        f"  Image Size   : {len(data):,} bytes ({len(data) / (1024 * 1024):.2f} MiB)"
    )
    return True, summary, data


def find_image_for_model(model: str) -> str:
    root = os.path.dirname(os.path.abspath(__file__))
    patterns = [
        os.path.join(root, "openwrt", "bin", "targets", "ath79", "tiny", f"*ubnt_{model}-squashfs-factory.bin"),
        os.path.join(root, "release", f"*ubnt_{model}-squashfs-factory.bin"),
    ]
    hits = []
    for pat in patterns:
        hits.extend(glob.glob(pat))
    if hits:
        return max(hits, key=os.path.getmtime)
    sys.exit(
        f"No built factory image found for model '{model}'.\n"
        f"Run ./build.sh first, or pass the path to *-squashfs-factory.bin directly."
    )


def check_local_route() -> str:
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        probe.connect((RECOVERY_IP, RECOVERY_PORT))
        src_ip = probe.getsockname()[0]
    except OSError:
        src_ip = ""
    finally:
        probe.close()
    return src_ip


def tftp_send(data: bytes, wait_sec: int) -> None:
    src_ip = check_local_route()
    if not src_ip.startswith("192.168.1.") or src_ip == RECOVERY_IP:
        print(
            f"\n[!] Notice: Your PC's current source IP toward {RECOVERY_IP} is '{src_ip or 'none'}'.\n"
            f"    U-Boot TFTP recovery expects your wired Ethernet adapter in 192.168.1.x/24 (e.g. 192.168.1.2):\n"
            f"      Linux   : sudo ip addr add 192.168.1.2/24 dev <eth-iface> && sudo ip link set <eth-iface> up\n"
            f"      macOS   : sudo ifconfig <enX> inet 192.168.1.2 netmask 255.255.255.0\n"
            f"      Windows : netsh interface ip set address \"Ethernet\" static 192.168.1.2 255.255.255.0\n",
            flush=True,
        )

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(1.5)

    wrq = struct.pack("!H", 2) + b"flash_update\x00octet\x00"
    print(
        f"\nWaiting up to {wait_sec}s for mFi U-Boot TFTP recovery at {RECOVERY_IP}:{RECOVERY_PORT} ...\n"
        f"  1. Unplug power from the mFi strip/socket (plug Ethernet into its LAN port).\n"
        f"  2. Hold down the RESET button with a paperclip while plugging power back in.\n"
        f"  3. Keep holding RESET (~10-15 seconds) until the status LED flashes alternating blue/amber,\n"
        f"     then release RESET. (Note: recovery mode does NOT answer ping; this script detects it automatically!)\n",
        flush=True,
    )

    deadline = time.time() + wait_sec
    peer = None
    attempt = 0
    while time.time() < deadline:
        attempt += 1
        try:
            sock.sendto(wrq, (RECOVERY_IP, RECOVERY_PORT))
            pkt, addr = sock.recvfrom(2048)
            if addr[0] != RECOVERY_IP or len(pkt) < 4:
                continue
            op, blk = struct.unpack("!HH", pkt[:4])
            if op == 5:
                err_msg = pkt[4:].rstrip(b"\x00").decode(errors="replace")
                sys.exit(f"\n[ERROR] Device rejected write request: {err_msg}")
            if op == 4 and blk == 0:
                peer = addr
                break
        except (socket.timeout, OSError):
            sys.stdout.write(f"\r  Probing {RECOVERY_IP}:69 ... ({int(max(0, deadline - time.time()))}s remaining) ")
            sys.stdout.flush()

    if peer is None:
        sys.exit(
            f"\n\n[TIMEOUT] No response from {RECOVERY_IP}:{RECOVERY_PORT} after {wait_sec}s.\n"
            f"Check your Ethernet cable, verify your PC has IP 192.168.1.2/24, and hold Reset ~12-15s at power-on."
        )

    total_blocks = len(data) // 512 + 1
    print(f"\n\nConnected to mFi bootloader at {peer[0]}:{peer[1]}! Sending {total_blocks} blocks ...", flush=True)
    t0 = time.time()

    for blk_num in range(1, total_blocks + 1):
        chunk = data[(blk_num - 1) * 512 : blk_num * 512]
        wire_blk = blk_num & 0xFFFF
        pkt = struct.pack("!HH", 3, wire_blk) + chunk
        acked = False

        for _ in range(15):
            sock.sendto(pkt, peer)
            wait_end = time.time() + 2.0
            while time.time() < wait_end:
                try:
                    rx, addr = sock.recvfrom(2048)
                except (socket.timeout, OSError):
                    break
                if addr[0] != RECOVERY_IP or len(rx) < 4:
                    continue
                op, rblk = struct.unpack("!HH", rx[:4])
                if op == 5:
                    err_msg = rx[4:].rstrip(b"\x00").decode(errors="replace")
                    sys.exit(f"\n[ERROR] Bootloader aborted at block {blk_num}: {err_msg}")
                if op == 4 and rblk == wire_blk:
                    peer = addr
                    acked = True
                    break
            if acked:
                break

        if not acked:
            sys.exit(f"\n[ERROR] Lost connection to device at block {blk_num}/{total_blocks}")

        if blk_num == total_blocks or blk_num % 250 == 0:
            pct = (blk_num * 100) // total_blocks
            sys.stdout.write(f"\r  Progress: [{pct:3d}%] {blk_num}/{total_blocks} blocks ")
            sys.stdout.flush()

    elapsed = time.time() - t0
    sock.close()
    print(
        f"\n\n[SUCCESS] Firmware uploaded in {elapsed:.1f}s!\n"
        f"IMPORTANT: Do NOT unplug power! The device is now erasing and writing NOR flash (~60-90 seconds)\n"
        f"and will reboot automatically.\n"
        f"  - With Ethernet plugged into your router, find it at http://mfi-<last6mac>.local/ (or your router's DHCP list).\n"
        f"  - Without a router/DHCP server, connect to the 'mFi-Setup-XXXX' Wi-Fi AP (or http://10.10.10.10/)."
    )


def main() -> None:
    ap = argparse.ArgumentParser(
        description="Verify and flash OpenWrt GPL factory firmware onto Ubiquiti mFi hardware via TFTP recovery."
    )
    ap.add_argument("image", nargs="?", help="Path to *-squashfs-factory.bin image")
    ap.add_argument(
        "--model",
        choices=sorted(KNOWN_MODELS.keys()),
        help="Auto-select built *-squashfs-factory.bin from ./release or ./openwrt/bin for this model",
    )
    ap.add_argument("--list-models", action="store_true", help="List supported Ubiquiti mFi model names and exit")
    ap.add_argument("--send", action="store_true", help="Transmit firmware to 192.168.1.20 via TFTP (omit for dry-run check)")
    ap.add_argument("--wait", type=int, default=90, help="Seconds to wait for device to enter TFTP recovery (default: 90)")
    args = ap.parse_args()

    if args.list_models:
        print("Supported Ubiquiti mFi models (--model <name>):")
        for k, desc in KNOWN_MODELS.items():
            print(f"  {k:<15} : {desc}")
        return

    if not args.image and not args.model:
        ap.print_help()
        sys.exit(1)

    img_path = args.image or find_image_for_model(args.model)
    if not os.path.isfile(img_path):
        sys.exit(f"File not found: {img_path}")

    ok, msg, data = verify_factory_image(img_path)
    if not ok:
        sys.exit(f"[INVALID IMAGE] {msg}")

    print(msg)
    if not args.send:
        print("\n(Dry-run check complete. Add '--send' to flash this image to 192.168.1.20.)")
        return

    tftp_send(data, max(10, args.wait))


if __name__ == "__main__":
    main()
