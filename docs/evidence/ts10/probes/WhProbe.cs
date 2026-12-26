// Probe TS10 WHServer via the licensed factory create path (whserver_names.cpp).
using System;
using System.Reflection;
using System.Runtime.InteropServices;

class WhProbe {
    [DllImport("ole32.dll")]
    static extern int CoGetClassObject(
        [MarshalAs(UnmanagedType.LPStruct)] Guid clsid, uint clsctx,
        IntPtr serverInfo, [MarshalAs(UnmanagedType.LPStruct)] Guid iid,
        out IntPtr pv);

    [DllImport("kernel32.dll")] static extern uint GetTickCount();

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    delegate int FactoryCreate(IntPtr self, uint a0, uint a1, ref Guid riid,
        [MarshalAs(UnmanagedType.BStr)] string name,
        out IntPtr outObj, out IntPtr outName);

    static uint Ror(uint v, int b) { return (v >> b) | (v << (32 - b)); }

    static object Get(object o, string member, object[] args) {
        return o.GetType().InvokeMember(member, BindingFlags.GetProperty,
                                        null, o, args);
    }

    [STAThread]
    static int Main(string[] args) {
        string mywork = args.Length > 0 ? args[0]
            : @"C:\Users\freek\Documents\TradeStation 10.0\EasyLanguage\WorkArea";
        Guid clsidCtl = new Guid("{7CEEA90C-D59E-11D3-8394-00C04F7BDF10}");
        Guid iidFactory = new Guid("{7CEEACBC-D59E-11D3-8394-00C04F7BDF10}");
        Guid iidCtl = new Guid("{7CEEA90A-D59E-11D3-8394-00C04F7BDF10}");

        uint tick = GetTickCount();
        uint scrambled =
            Ror((((tick >> 12) & 0xFFFF) | 0x160000u) ^ 0x1256abefu, 6);
        string name = string.Format("{0},{1}", 268435478u, scrambled);
        Console.WriteLine("factory name: " + name);

        IntPtr fact;
        int hr = CoGetClassObject(clsidCtl, 0x17, IntPtr.Zero, iidFactory,
                                  out fact);
        Console.WriteLine("CoGetClassObject hr=0x{0:X8}", hr);
        if (hr < 0) return 2;

        IntPtr vtbl = Marshal.ReadIntPtr(fact);
        IntPtr createPtr = Marshal.ReadIntPtr(vtbl, 8 * IntPtr.Size);
        var create = Marshal.GetDelegateForFunctionPointer<FactoryCreate>(
            createPtr);
        IntPtr obj, outName;
        hr = create(fact, 0, 0, ref iidCtl, name, out obj, out outName);
        string outNameS = outName != IntPtr.Zero
            ? Marshal.PtrToStringBSTR(outName) : "(null)";
        Console.WriteLine("create hr=0x{0:X8} obj=0x{1:X} outName={2}",
                          hr, obj.ToInt64(), outNameS);
        if (hr < 0) return 3;

        object ctl = Marshal.GetObjectForIUnknown(obj);
        object whouse;
        try {
            whouse = Get(ctl, "WHouseEx", new object[] { mywork, 1 });
        } catch (Exception e) {
            Console.WriteLine("WHouseEx(propget) failed: " + e.Message);
            try {
                whouse = ctl.GetType().InvokeMember("WHouseEx",
                    BindingFlags.InvokeMethod, null, ctl,
                    new object[] { mywork, 1 });
                Console.WriteLine("WHouseEx as method worked");
            } catch (Exception e2) {
                Console.WriteLine("WHouseEx(method) failed: " + e2.Message);
                return 4;
            }
        }
        Console.WriteLine("WHouseEx -> " + whouse);

        int[] types = { 0, 1, 2, 1282, 5122 };
        foreach (int t in types) {
            try {
                short st = (short)t;
                object cnt = Get(whouse, "ProgramsCountByType",
                                 new object[] { st });
                object nxt = Get(whouse, "NextId", new object[] { st });
                int nextId = Convert.ToInt32(nxt);
                var names = new System.Text.StringBuilder();
                for (int id = 1; id < nextId && id < 2000; id++) {
                    object prog = Get(whouse, "ProgramById",
                                      new object[] { st, id });
                    if (prog == null) continue;
                    object nm = Get(prog, "Name", new object[0]);
                    if (nm != null) names.Append(nm).Append("; ");
                    Marshal.ReleaseComObject(prog);
                }
                Console.WriteLine("whType={0} count={1} nextId={2} names=[{3}]",
                                  t, cnt, nxt, names);
            } catch (Exception e) {
                Console.WriteLine("whType={0} ERROR {1}", t, e.Message);
            }
        }
        return 0;
    }
}
