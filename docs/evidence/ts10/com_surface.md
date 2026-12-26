# TS10 evidence: WHServer COM surface -- VERIFIED END-TO-END

Live probe executed 2026-12-26 (docs\evidence\ts10\probes\WhProbe.cs compiled
x86). The ENTIRE whserver_names.cpp / whserver_recycle.cpp COM contract
works against the TS10 WHServer unchanged.

## Registry (32-bit hive only, as before)

- `HKLM\SOFTWARE\WOW6432Node\Classes\CLSID\{7CEEA90C-D59E-11D3-8394-00C04F7BDF10}`
  -> LocalServer32 = TS10 `WHServer.exe`, ProgID `ORWWHServer.Control.1`,
  TypeLib `{7CEEA906-...}`.
- Registered ONLY under WOW6432Node -- a 64-bit client must pass
  `CLSCTX_ACTIVATE_32_BIT_SERVER` (0x40000) or use a 32-bit process.
  Our tool is x86, so unchanged.

## Licensed factory create -- works verbatim

- `CoGetClassObject(CLSID ctl, IID factory {7CEEACBC-D59E-11D3-8394-00C04F7BDF10})`
  -> S_OK.
- Factory vtable slot 8 call with license-style name
  `"268435478,<scrambled tick>"` (`_lrotr(((tick>>12)&0xFFFF|0x160000)^0x1256abef,6)`)
  -> S_OK, outObj non-null, outName `"268435479,<tick2>"` returned --
  the activation contract (KB Sec. 17) is identical.
- Unlicensed `New-Object`/`CoCreateInstance` still fails
  `0x80040112 Class is not licensed` -- the mechanism is still required.

## WHouseEx + IWHouse enumeration -- works verbatim

- `WHouseEx(DirName="C:\Users\freek\Documents\TradeStation 10.0\EasyLanguage\WorkArea", Create=1)`
  via DISPATCH_PROPERTYGET -> VT_DISPATCH IWHouse.
  The DirName argument is the WorkArea dir (replaces `<root>\MyWork`).
- ProgramsCountByType/NextId/ProgramById/Name resolved by name via
  GetIDsOfNames and returned real data for expanded whTypes
  0, 1, 2, 1282, 5122 (e.g. whType=2 listed 16 indicators including the
  probe; count/nextId/name semantics identical, sparse-id walk still
  returns null for vacant ids).
- WHServer.exe still exports the same dispid names in its strings
  (WHouseEx, ProgramsCountByType, ProgramById, NextId, ForceShutDown,
  IWHouse).

## m_nLock census VAs -- re-derived for v10

- v10 WHServer.exe image constants: size 345168 bytes,
  TimeDateStamp 0x6AFB7211, CheckSum 0x0005A141, image base 0x400000.
- Lock callback (same shape as v9.5: LOCK INC on add-ref, LOCK XADD
  decrement on release, SetEvent when count hits 1) found at
  ~0x4215E0 with:
  - `F0 FF 05 58 3A 44 00`  LOCK INC DWORD [0x00443A58]  -> kWhLockVa
  - `F0 0F C1 05 58 3A 44 00` LOCK XADD [0x00443A58] (dec via EAX=-1)
  - `C6 05 88 3A 44 00 01` mov byte [0x00443A88],1 -> kWhActivityVa
  - `FF 35 84 3A 44 00` push [0x00443A84] -> event handle
- So v10: kWhLockVa = 0x00443A58, kWhActivityVa = 0x00443A88.
  (v9.5: 0x43F8A8 / 0x43F8D8, image 295368/0x5C016EF8/0x00055BF2.)
- +7-per-client session ref semantics assumed unchanged (mechanism is
  orlib20-side); confirm during implementation by watching the count
  while our process attaches.
