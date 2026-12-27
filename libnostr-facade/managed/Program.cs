using System;
using System.Linq;
using System.Runtime.InteropServices;
static class Smoke
{
    const string Lib = "nostr-facade";
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern uint nf_abi_version();
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern int nf_nip44_encrypt([MarshalAs(UnmanagedType.LPUTF8Str)] string sk,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string pk, byte[] bytes, uint n, out IntPtr cipher);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern int nf_nip44_decrypt([MarshalAs(UnmanagedType.LPUTF8Str)] string sk,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string pk, IntPtr cipher, out IntPtr bytes, out uint n);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern void nf_free(IntPtr p);

    static void Main(string[] args)
    {
        if (RuntimeInformation.ProcessArchitecture != Architecture.Arm64)
            throw new Exception("Managed smoke requires an ARM64 process");
        NativeLibrary.SetDllImportResolver(typeof(Smoke).Assembly, (name, asm, path) =>
            name == Lib ? NativeLibrary.Load(args[0]) : IntPtr.Zero);
        if (nf_abi_version() != 1) throw new Exception("Wrong ABI");
        var sk1 = new string('0', 63) + "1";
        var sk2 = new string('0', 63) + "2";
        const string pk1 = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
        const string pk2 = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
        byte[] message = { 0, 9, 255, 195, 169 };
        IntPtr cipher = IntPtr.Zero, plain = IntPtr.Zero;
        try
        {
            if (nf_nip44_encrypt(sk1, pk2, message, (uint)message.Length, out cipher) != 0 ||
                nf_nip44_decrypt(sk2, pk1, cipher, out plain, out uint n) != 0 || n != message.Length)
                throw new Exception("NIP-44 ABI call failed");
            var decoded = new byte[n];
            Marshal.Copy(plain, decoded, 0, decoded.Length);
            if (!decoded.SequenceEqual(message)) throw new Exception("NIP-44 byte mismatch");
            Console.WriteLine("ARM64 C# P/Invoke: ABI 1 and NIP-44 binary round trip PASS");
        }
        finally { nf_free(plain); nf_free(cipher); }
    }
}
