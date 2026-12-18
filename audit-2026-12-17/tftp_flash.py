#!/usr/bin/env python3
"""Send an mFi factory image to U-Boot TFTP recovery (binary mode, 192.168.1.20).

Usage: tftp_flash.py IMAGE [--send]      without --send it only checks the file
"""
import socket, struct, sys, pathlib, time
HOST = "192.168.1.20"
img = pathlib.Path(sys.argv[1]); data = img.read_bytes()
if "mpower-pro-squashfs-factory" not in img.name or data[:4] not in (b"UBNT", b"OPEN") or b"MF.ar933x" not in data[:64]:
    sys.exit(f"refused: {img.name} is not an mPower Pro (US) factory image")
print(f"{img.name}: {len(data)} bytes, header {data[4:60].split(bytes(1))[0].decode(errors='replace')}")
if "--send" not in sys.argv: sys.exit(0)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(2)
def exchange(pkt, addr, want, tries=15):
    for _ in range(tries):
        s.sendto(pkt, addr)
        end = time.time() + 2
        while time.time() < end:
            try: r, a = s.recvfrom(2048)
            except (socket.timeout, OSError): break
            if a[0] != HOST: continue
            op, n = struct.unpack("!HH", r[:4])
            if op == 5: sys.exit(f"device refused: {r[4:].rstrip(bytes(1)).decode(errors='replace')}")
            if op == 4 and n == want: return a
    sys.exit(f"no answer for block {want}")
peer = exchange(struct.pack("!H", 2) + b"flash_update\0octet\0", (HOST, 69), 0)
blocks = len(data) // 512 + 1
for i in range(1, blocks + 1):
    peer = exchange(struct.pack("!HH", 3, i & 0xffff) + data[(i-1)*512:i*512], peer, i & 0xffff)
    if i % 2000 == 0: print(f"  {i}/{blocks}", flush=True)
print("transfer complete: do NOT remove power until the strip restarts by itself")
