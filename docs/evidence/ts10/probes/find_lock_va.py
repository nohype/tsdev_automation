import struct, sys

f = r"C:\Program Files (x86)\TradeStation 10.0\Program\WHServer.exe"
b = open(f, "rb").read()

# parse PE to map file offset -> RVA (image base 0x400000)
e_lfanew = struct.unpack_from("<I", b, 0x3C)[0]
nsec = struct.unpack_from("<H", b, e_lfanew + 6)[0]
opt = e_lfanew + 24
img_base = struct.unpack_from("<I", b, opt + 28)[0]
secs = []
so = opt + struct.unpack_from("<H", b, e_lfanew + 20)[0]
for i in range(nsec):
    o = so + i * 40
    name = b[o:o+8].rstrip(b"\0").decode("ascii", "replace")
    vsize, vaddr, rsize, raddr = struct.unpack_from("<IIII", b, o + 8)
    secs.append((name, vaddr, vsize, raddr, rsize))

def off2va(off):
    for name, va, vs, ra, rs in secs:
        if ra <= off < ra + rs:
            return img_base + va + (off - ra)
    return None

# scan for F0 FF 05 <addr> (lock inc) and F0 FF 0D <addr> (lock dec)
for i in range(len(b) - 6):
    if b[i] == 0xF0 and b[i+1] == 0xFF and b[i+2] in (0x05, 0x0D):
        addr = struct.unpack_from("<I", b, i + 3)[0]
        va = off2va(i)
        if va:
            print("%s %s [0x%08X]  at 0x%08X" % (
                "LOCK.INC" if b[i+2] == 0x05 else "LOCK.DEC", "", addr, va))
