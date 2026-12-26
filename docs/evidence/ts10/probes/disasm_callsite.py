import struct, sys

path = sys.argv[1]
iat_va = int(sys.argv[2], 16)
back = int(sys.argv[3]) if len(sys.argv) > 3 else 96

b = open(path, "rb").read()
e = struct.unpack_from("<I", b, 0x3C)[0]
nsec = struct.unpack_from("<H", b, e + 6)[0]
opt = e + 24
img_base = struct.unpack_from("<I", b, opt + 28)[0]
nsec_opt = struct.unpack_from("<H", b, e + 20)[0]
so = opt + nsec_opt
secs = []
for i in range(nsec):
    o = so + i * 40
    vsize, vaddr, rsize, raddr = struct.unpack_from("<IIII", b, o + 8)
    secs.append((vaddr, vsize, raddr, rsize))

needle = b"\xFF\x15" + struct.pack("<I", iat_va)
pos = 0
hits = []
while True:
    i = b.find(needle, pos)
    if i < 0:
        break
    va = None
    for vaddr, vsize, raddr, rsize in secs:
        if raddr <= i < raddr + rsize:
            va = img_base + vaddr + (i - raddr)
    hits.append((i, va))
    pos = i + 1

print(f"{len(hits)} call sites")
for off, va in hits:
    print(f"--- at 0x{va:08X}")
    start = max(0, off - back)
    print(" ".join(f"{x:02X}" for x in b[start:off + 24]))
