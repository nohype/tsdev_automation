// Call orlib20's GetWorkareaPath export from a bare process.
using System;
using System.Runtime.InteropServices;
using System.Text;

class WaPath {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetDllDirectory(string lpPathName);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr LoadLibrary(string lpFileName);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr GetProcAddress(IntPtr hModule, string procName);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    delegate void GetWorkareaPathFn(IntPtr buf, UIntPtr size);

    static int Main() {
        const string prog = @"C:\Program Files (x86)\TradeStation 10.0\Program";
        SetDllDirectory(prog);
        IntPtr h = LoadLibrary(prog + @"\orlib20.dll");
        if (h == IntPtr.Zero) { Console.WriteLine("LoadLibrary err=" + Marshal.GetLastWin32Error()); return 2; }
        IntPtr p = GetProcAddress(h, "GetWorkareaPath");
        if (p == IntPtr.Zero) { Console.WriteLine("GetProcAddress failed"); return 3; }
        var fn = Marshal.GetDelegateForFunctionPointer<GetWorkareaPathFn>(p);
        IntPtr buf = Marshal.AllocHGlobal(1024);
        Marshal.WriteByte(buf, (byte)'?');
        try {
            fn(buf, (UIntPtr)1024);
            Console.WriteLine("GetWorkareaPath -> '" + Marshal.PtrToStringAnsi(buf) + "'");
        } catch (Exception e) {
            Console.WriteLine("call threw: " + e.Message);
            return 4;
        }
        return 0;
    }
}
