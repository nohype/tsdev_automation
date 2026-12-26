"""Probe TS10 WHServer via the licensed factory create path (whserver_names.cpp)."""
import ctypes
import sys
from ctypes import byref, POINTER, c_void_p, c_uint, c_ulong, HRESULT, WINFUNCTYPE

import comtypes
from comtypes import GUID, IUnknown
from comtypes.automation import IDispatch, BSTR, VARIANT

CLSID_CTL = GUID("{7CEEA90C-D59E-11D3-8394-00C04F7BDF10}")
IID_FACTORY = GUID("{7CEEACBC-D59E-11D3-8394-00C04F7BDF10}")
IID_CTL = GUID("{7CEEA90A-D59E-11D3-8394-00C04F7BDF10}")

MYWORK = sys.argv[1] if len(sys.argv) > 1 else (
    r"C:\Users\freek\Documents\TradeStation 10.0\EasyLanguage\WorkArea")


def ror32(v, b):
    return ((v >> b) | (v << (32 - b))) & 0xFFFFFFFF


def main():
    comtypes.CoInitializeEx(comtypes.COINIT_APARTMENTTHREADED)
    tick = ctypes.windll.kernel32.GetTickCount()
    scrambled = ror32((((tick >> 12) & 0xFFFF) | 0x160000) ^ 0x1256ABEF, 6)
    name = "%u,%u" % (268435478, scrambled)
    print("factory name:", name)

    factory = c_void_p()
    # CLSCTX_ALL(0x17) | CLSCTX_ACTIVATE_32_BIT_SERVER(0x40000): WHServer is x86
    hr = comtypes._CoGetClassObject(CLSID_CTL, 0x17 | 0x40000, None,
                                    IID_FACTORY, byref(factory))
    print("CoGetClassObject hr=0x%08X ptr=%s" % (hr & 0xFFFFFFFF, factory))
    if hr < 0 or not factory:
        return 2

    # vtable slot 8: create(self, a0, a1, riid, name, outObj, outName)
    vtbl = ctypes.cast(factory, POINTER(c_void_p))
    CreateFn = WINFUNCTYPE(HRESULT, c_void_p, c_uint, c_uint,
                           POINTER(GUID), BSTR, POINTER(c_void_p),
                           POINTER(BSTR))
    create = CreateFn(vtbl[8])
    out_obj = c_void_p()
    out_name = BSTR()
    hr = create(factory.value, 0, 0, byref(IID_CTL), BSTR(name),
                byref(out_obj), byref(out_name))
    print("factory create hr=0x%08X obj=%s outName=%r"
          % (hr & 0xFFFFFFFF, out_obj, out_name.value))
    if hr < 0 or not out_obj:
        return 3

    punk = ctypes.cast(out_obj, POINTER(IUnknown))
    try:
        disp = punk.QueryInterface(IDispatch)
    except Exception as e:
        print("QI IDispatch failed:", e)
        return 4
    d = comtypes.client.dynamic.Dispatch(disp)
    whouse = d.WHouseEx(MYWORK, 1)
    print("WHouseEx ->", whouse)
    wh = comtypes.client.dynamic.Dispatch(whouse)

    # Expanded whTypes from tsdev_lib.h ComponentType (SSOT)
    for t in (0, 1, 2, 1282, 5122):
        try:
            cnt = wh.ProgramsCountByType(t)
            nxt = wh.NextId(t)
            names = []
            for i in range(1, nxt):
                p = wh.ProgramById(t, i)
                if p is not None:
                    names.append(comtypes.client.dynamic.Dispatch(p).Name)
            print("whType=%d count=%s nextId=%s names=%r" % (t, cnt, nxt, names))
        except Exception as e:
            print("whType=%d ERROR %r" % (t, e))
    return 0


if __name__ == "__main__":
    sys.exit(main())
