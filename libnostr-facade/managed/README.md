# Windows ARM64 P/Invoke smoke

Build the native facade with `BUILD_SHARED_LIBS=ON` and
`BUILD_NOSTR_FACADE=ON`. On Windows ARM64, put the native dependency DLL
directories (including the CLANGARM64 runtime, for a build-tree smoke) on the
test process's PATH. Run with the ARM64 .NET SDK and its installed targeting
pack, from a disposable copy of this directory:

```powershell
$env:DOTNET_GENERATE_ASPNET_CERTIFICATE = 'false'
dotnet run --project Smoke.csproj --configuration Release -p:UseSharedCompilation=false -- "C:\path\to\libnostr-facade.dll" "C:\path\to\private_message.json"
```

To use another installed targeting pack, pass `-p:SmokeFramework=net9.0`
(or the corresponding framework). The project uses no NuGet packages or
feeds. The probe checks the process architecture, ABI generation, explicit
cdecl imports, and allocator-paired release of a binary NIP-44 round trip,
including NUL and non-ASCII bytes. It also round-trips a native invite without
relay I/O and runs the nine shared Swarmstr `docs/protocols/schema/gateway-v4/vectors/private_message.json`
cases. Local decryption with the fixture key simulates the remote signer; the
new verification APIs receive only the decrypted JSON and the public inputs.
This does not qualify live signing or pairing, DPAPI, trimming, signed packaging,
or production DLL loading policy.
