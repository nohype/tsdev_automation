import pefile

FILES = {
    "v95": r"C:\Users\freek\projects\tsdev_automation\tests\fixtures\orlib20_baseline.dll",
    "v10": r"C:\Program Files (x86)\TradeStation 10.0\Program\orlib20.dll",
}
ORDS = [28, 57, 66, 67, 69, 70, 85]

for tag, path in FILES.items():
    pe = pefile.PE(path)
    ex = {e.ordinal: e.address for e in pe.DIRECTORY_ENTRY_EXPORT.symbols}
    print("===", tag)
    for o in ORDS:
        rva = ex[o]
        data = pe.get_data(rva, 40)
        print("ord%-3d rva=0x%06X  %s" % (o, rva, " ".join("%02X" % x for x in data)))
