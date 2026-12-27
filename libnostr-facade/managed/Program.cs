using System;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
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
        [MarshalAs(UnmanagedType.LPUTF8Str)] string pk,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string cipher, out IntPtr bytes, out uint n);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern void nf_free(IntPtr p);

    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern void nf_secret_free(IntPtr p, uint n);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern int nf_signer_invite(IntPtr[] relays, uint count, IntPtr perms, IntPtr name,
        out IntPtr signer, out IntPtr uri);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern int nf_signer_invite_export(IntPtr signer, out IntPtr blob, out uint n);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern int nf_signer_invite_import(IntPtr blob, uint n, out IntPtr signer, out IntPtr uri);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern void nf_signer_free(IntPtr signer);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern int nf_nip59_verify_seal([MarshalAs(UnmanagedType.LPUTF8Str)] string wrap,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string recipient,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string seal, out IntPtr verified);
    [DllImport(Lib, CallingConvention=CallingConvention.Cdecl, ExactSpelling=true)]
    static extern int nf_nip59_verify_rumor([MarshalAs(UnmanagedType.LPUTF8Str)] string seal,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string recipient, uint kind,
        [MarshalAs(UnmanagedType.LPUTF8Str)] string rumor, out IntPtr verified);

    static string Text(IntPtr p) => Marshal.PtrToStringUTF8(p) ?? throw new Exception("Missing UTF-8 output");

    static int Utf8Length(IntPtr p)
    {
        if (p == IntPtr.Zero) return 0;
        int len = 0;
        while (Marshal.ReadByte(p, len) != 0) len++;
        return len;
    }

    static void InviteRoundTrip()
    {
        IntPtr relay = Marshal.StringToCoTaskMemUTF8("wss://relay.example");
        IntPtr signer = IntPtr.Zero, uri = IntPtr.Zero, restored = IntPtr.Zero, blob = IntPtr.Zero;
        uint len = 0;
        try
        {
            if (nf_signer_invite(new[] { relay }, 1, IntPtr.Zero, IntPtr.Zero, out signer, out uri) != 0 ||
                nf_signer_invite_export(signer, out blob, out len) != 0)
                throw new Exception("Invite creation/export failed");
            nf_signer_free(signer);
            signer = IntPtr.Zero;
            if (nf_signer_invite_import(blob, len, out signer, out restored) != 0 ||
                Utf8Length(restored) == 0 || Utf8Length(uri) != Utf8Length(restored))
                throw new Exception("Invite restore failed");
            for (int i = 0, n = Utf8Length(uri); i < n; i++)
                if (Marshal.ReadByte(uri, i) != Marshal.ReadByte(restored, i))
                    throw new Exception("Restored invite differs");
        }
        finally
        {
            nf_signer_free(signer);
            nf_secret_free(uri, (uint)Utf8Length(uri));
            nf_secret_free(restored, (uint)Utf8Length(restored));
            nf_secret_free(blob, len);
            Marshal.FreeCoTaskMem(relay);
        }
    }

    // Test-only stand-in for the external NIP-46 signer. The verifier receives
    // plaintext, never the recipient secret; fixture byte comparison is separate.
    static string Decrypt(string sk, JsonElement envelope)
    {
        if (nf_nip44_decrypt(sk, envelope.GetProperty("pubkey").GetString(),
            envelope.GetProperty("content").GetString(), out IntPtr bytes, out uint n) != 0)
            throw new Exception("Fixture decryption failed");
        try
        {
            byte[] managed = new byte[n];
            Marshal.Copy(bytes, managed, 0, managed.Length);
            return new UTF8Encoding(false, true).GetString(managed);
        }
        finally { nf_secret_free(bytes, n); }
    }

    static void Vectors(string path, string recipient)
    {
        using var doc = JsonDocument.Parse(File.ReadAllBytes(path));
        string sk = doc.RootElement.GetProperty("recipient_secret").GetString();
        int passed = 0;
        foreach (var row in doc.RootElement.GetProperty("cases").EnumerateArray())
        {
            string name = row.GetProperty("name").GetString();
            string reject = row.GetProperty("reject_at").GetString();
            uint kind = row.GetProperty("profile").GetString() switch {
                "chat_input" => 1450, "chat_run" => 1451, "nip17" => 14,
                _ => throw new Exception("Unknown fixture profile")
            };
            var wrap = row.GetProperty("wrap");
            string sealText = Decrypt(sk, wrap);
            if (sealText != row.GetProperty("seal_json").GetString())
                throw new Exception($"{name}: seal plaintext mismatch");
            int sealRc = nf_nip59_verify_seal(wrap.GetRawText(), recipient, sealText, out IntPtr seal);
            try
            {
                if (reject is "wrap_signature" or "seal_signature" or "seal_tags")
                {
                    if (sealRc != -1 || seal != IntPtr.Zero) throw new Exception($"{name}: seal phase accepted");
                }
                else
                {
                    if (sealRc != 0 || !JsonNode.DeepEquals(JsonNode.Parse(sealText), JsonNode.Parse(Text(seal))))
                        throw new Exception($"{name}: seal phase failed");
                    using var signed = JsonDocument.Parse(Text(seal));
                    string rumorText = Decrypt(sk, signed.RootElement);
                    if (rumorText != row.GetProperty("rumor_json").GetString())
                        throw new Exception($"{name}: rumor plaintext mismatch");
                    int rumorRc = nf_nip59_verify_rumor(Text(seal), recipient, kind, rumorText, out IntPtr rumor);
                    try
                    {
                        if (reject is "rumor_author" or "rumor_recipient")
                        {
                            if (rumorRc != -1 || rumor != IntPtr.Zero) throw new Exception($"{name}: rumor phase accepted");
                        }
                        else if (reject != "" || rumorRc != 0 ||
                                 !JsonNode.DeepEquals(JsonNode.Parse(rumorText), JsonNode.Parse(Text(rumor))))
                            throw new Exception($"{name}: canonical rumor mismatch");
                    }
                    finally { nf_free(rumor); }
                }
                Console.WriteLine($"{name}: PASS");
                passed++;
            }
            finally { nf_free(seal); }
        }
        if (passed != 9) throw new Exception($"Expected 9 vectors, saw {passed}");
    }

    static void Main(string[] args)
    {
        if (RuntimeInformation.ProcessArchitecture != Architecture.Arm64)
            throw new Exception("Managed smoke requires an ARM64 process");
        NativeLibrary.SetDllImportResolver(typeof(Smoke).Assembly, (name, asm, path) =>
            name == Lib ? NativeLibrary.Load(args[0]) : IntPtr.Zero);
        if (args.Length != 2) throw new Exception("Pass the absolute DLL path and private_message.json");
        if (nf_abi_version() != 2) throw new Exception("Wrong ABI");
        var sk1 = new string('0', 63) + "1";
        var sk2 = new string('0', 63) + "2";
        const string pk1 = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
        const string pk2 = "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5";
        byte[] message = { 0, 9, 255, 195, 169 };
        IntPtr cipher = IntPtr.Zero, plain = IntPtr.Zero;
        try
        {
            if (nf_nip44_encrypt(sk1, pk2, message, (uint)message.Length, out cipher) != 0 ||
                nf_nip44_decrypt(sk2, pk1, Text(cipher), out plain, out uint n) != 0 || n != message.Length)
                throw new Exception("NIP-44 ABI call failed");
            var decoded = new byte[n];
            Marshal.Copy(plain, decoded, 0, decoded.Length);
            if (!decoded.SequenceEqual(message)) throw new Exception("NIP-44 byte mismatch");
        }
        finally { nf_free(plain); nf_free(cipher); }
        InviteRoundTrip();
        Vectors(args[1], pk1);
        Console.WriteLine("ARM64 C# P/Invoke: ABI 2, ABI 1 NIP-44, invite restore and 9/9 vectors PASS");
    }
}
