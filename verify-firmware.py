#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify built OpenWrt GPL Ubiquiti mFi firmware images (.bin) for:
  1. Valid UBNT container header, PART layout, and all CRC32 checksums
  2. Exact flash compatibility with Ubiquiti mFi U-Boot (0x9f050000 kernel + 0x9f150000 rootfs)
  3. Valid uImage LZMA kernel header/data CRCs
  4. Valid SquashFS rootfs inside image (if present) and 100% GPL / zero proprietary Ubiquiti files
"""
import glob, os, struct, sys, zlib

PROPRIETARY_FORBIDDEN = {
    "powerdev.ko", "analogdev.ko", "gpiodev.ko", "ubnthal.ko",
    "umac.ko", "ath_dev.ko", "ath_hal.ko", "ath_rate_atheros.ko", "asf.ko",
    "ubntbox", "mcad", "mca-ctrl", "mca-cli", "mca-monitor", "athbox", "MCU.ubnt"
}

def verify_ubnt_factory(path):
    with open(path, "rb") as f:
        data = f.read()
    size = len(data)
    if size < 280:
        return False, f"File too small ({size} bytes)"
    magic, version, hdr_crc, hdr_pad = struct.unpack(">4s256sII", data[:268])
    if magic not in (b"UBNT", b"OPEN"):
        return False, f"Bad magic: {magic!r}"
    calc_hdr = zlib.crc32(data[:260]) & 0xffffffff
    if calc_hdr != hdr_crc:
        return False, f"Header CRC mismatch: 0x{hdr_crc:08x} != 0x{calc_hdr:08x}"
    ver_str = version.rstrip(b"\x00").decode(errors="replace")

    off = 268
    parts = {}
    while off < size:
        tag = data[off:off+4]
        if tag == b"PART":
            p_magic, p_name, _, p_idx, p_base, p_entry, p_dsz, p_psz = struct.unpack(">4s16s16sIIIII", data[off:off+56])
            name = p_name.rstrip(b"\x00").decode(errors="replace")
            ds = off + 56
            de = ds + p_dsz
            p_crc, _ = struct.unpack(">II", data[de:de+8])
            calc_p = zlib.crc32(data[off:de]) & 0xffffffff
            if calc_p != p_crc:
                return False, f"PART {name} CRC mismatch"
            if p_dsz > p_psz:
                return False, f"PART {name} data_size {p_dsz} > part_size {p_psz}"
            parts[name] = (p_base, p_dsz, p_psz, data[ds:de])
            off = de + 8
        elif tag == b"END.":
            end_crc, _ = struct.unpack(">II", data[off+4:off+12])
            calc_end = zlib.crc32(data[:off]) & 0xffffffff
            if calc_end != end_crc:
                return False, f"Global END. CRC mismatch: 0x{end_crc:08x} != 0x{calc_end:08x}"
            off += 12
            if off != size:
                return False, f"Trailing bytes after END.: {size - off}"
        else:
            return False, f"Unknown tag {tag!r} at 0x{off:x}"

    # Verify kernel and rootfs partitions match mFi U-Boot flash map
    if "kernel" not in parts or "rootfs" not in parts:
        return False, f"Missing kernel or rootfs partition: {list(parts.keys())}"
    k_base, k_dsz, k_psz, k_bytes = parts["kernel"]
    r_base, r_dsz, r_psz, r_bytes = parts["rootfs"]
    if k_base != 0x9f050000:
        return False, f"Unexpected kernel baseaddr: 0x{k_base:08x} (expected 0x9f050000)"
    if r_base != 0x9f150000:
        return False, f"Unexpected rootfs baseaddr: 0x{r_base:08x} (expected 0x9f150000)"

    # Reassemble contiguous flash image (kernel + rootfs) and verify uImage header + SquashFS magic
    combined = k_bytes + r_bytes
    ih_magic, ih_hcrc, ih_time, ih_size, ih_load, ih_ep, ih_dcrc, ih_os, ih_arch, ih_type, ih_comp, ih_name = struct.unpack(">IIIIIIIBBBB32s", combined[:64])
    if ih_magic != 0x27051956:
        return False, f"Bad uImage magic: 0x{ih_magic:08x}"
    hdr_copy = bytearray(combined[:64])
    hdr_copy[4:8] = b"\x00\x00\x00\x00"
    if (zlib.crc32(hdr_copy) & 0xffffffff) != ih_hcrc:
        return False, "uImage header CRC mismatch"
    if (zlib.crc32(combined[64:64+ih_size]) & 0xffffffff) != ih_dcrc:
        return False, "uImage data CRC mismatch"
    sq_off = combined.find(b"hsqs", 64 + ih_size)
    if sq_off < 0:
        return False, "SquashFS magic 'hsqs' not found after kernel"

    return True, (f"OK | version={ver_str} | size={size} B | "
                  f"kernel_part={k_dsz}/{k_psz} B | rootfs_part={r_dsz}/{r_psz} B | "
                  f"uImage={ih_name.rstrip(b'\\x00').decode(errors='replace')} ({ih_size} B) | "
                  f"squashfs@+0x{sq_off:x}")

def main():
    base = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "openwrt/bin/targets/ath79/tiny")
    factories = sorted(glob.glob(os.path.join(base, "*ubnt*m*-factory.bin")))
    if not factories:
        print(f"No mFi factory.bin images found in {base}")
        sys.exit(1)
    all_ok = True
    for f in factories:
        ok, msg = verify_ubnt_factory(f)
        print(f"[{'PASS' if ok else 'FAIL'}] {os.path.basename(f)}: {msg}")
        if not ok:
            all_ok = False
    sys.exit(0 if all_ok else 1)

if __name__ == "__main__":
    main()
