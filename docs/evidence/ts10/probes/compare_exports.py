import json
import sys
from pathlib import Path

import pefile

BASELINE = Path(r"C:\Users\freek\projects\tsdev_automation\tests\fixtures\orlib20_baseline.dll")
TS10 = Path(r"C:\Program Files (x86)\TradeStation 10.0\Program\orlib20.dll")
REQUIRED_NAMES = [
    "_OrlibInit@8",
    "_OrlibExit@0",
    "FindExistPos",
    "_CreateEntryEX@24",
    "_SaveModule_New@20",
    "_VerifyModule_New@20",
    "_CloseWarehouseForCurrentThreadAndPath@4",
    "_LoadTextFileEX@16",
    "_LoadMasterRecsEX@16",
    "_GetMasterRecByType@16",
    "GetDependencies",
    "_DeleteDependencyList@4",
]
REQUIRED_ORDINALS = [28, 57, 66, 67, 69, 70, 85]


def exports(path):
    pe = pefile.PE(str(path), fast_load=False)
    exp = pe.DIRECTORY_ENTRY_EXPORT
    rows = []
    for e in exp.symbols:
        name = e.name.decode("ascii", errors="replace") if e.name else None
        rows.append({"name": name, "ordinal": e.ordinal, "rva": e.address})
    return pe, rows


def by_name(rows):
    return {r["name"]: r for r in rows if r["name"]}


def by_ord(rows):
    return {r["ordinal"]: r for r in rows}


def main():
    pe_old, old = exports(BASELINE)
    pe_new, new = exports(TS10)
    old_names, new_names = by_name(old), by_name(new)
    old_ords, new_ords = by_ord(old), by_ord(new)
    required = []
    for name in REQUIRED_NAMES:
        o = old_names.get(name)
        n = new_names.get(name)
        required.append({
            "kind": "name",
            "key": name,
            "old": o,
            "new": n,
            "status": "same_rva" if o and n and o["rva"] == n["rva"] else "present_shifted" if o and n else "missing_ts10" if o else "added_or_missing_old",
        })
    for ordinal in REQUIRED_ORDINALS:
        o = old_ords.get(ordinal)
        n = new_ords.get(ordinal)
        required.append({
            "kind": "ordinal",
            "key": ordinal,
            "old": o,
            "new": n,
            "status": "same_rva" if o and n and o["rva"] == n["rva"] else "present_shifted" if o and n else "missing_ts10" if o else "added_or_missing_old",
        })
    result = {
        "baseline": str(BASELINE),
        "ts10": str(TS10),
        "baseline_export_count": len(old),
        "ts10_export_count": len(new),
        "baseline_named_count": len(old_names),
        "ts10_named_count": len(new_names),
        "removed_names": sorted(set(old_names) - set(new_names)),
        "added_names": sorted(set(new_names) - set(old_names)),
        "required": required,
    }
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
