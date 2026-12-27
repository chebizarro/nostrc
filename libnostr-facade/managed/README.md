# Windows ARM64 P/Invoke smoke

Build the native facade with `BUILD_SHARED_LIBS=ON` and
`BUILD_NOSTR_FACADE=ON`. On Windows ARM64, put the native dependency DLL
directories (including the CLANGARM64 runtime, for a build-tree smoke) on the
test process's PATH. Run with the ARM64 .NET SDK and its installed targeting
pack, from a disposable copy of this directory:

```powershell
$env:DOTNET_GENERATE_ASPNET_CERTIFICATE = 'false'
dotnet run --project Smoke.csproj --configuration Release -p:UseSharedCompilation=false -- "C:\path\to\libnostr-facade.dll"
```

To use another installed targeting pack, pass `-p:SmokeFramework=net9.0`
(or the corresponding framework). The project uses no NuGet packages or
feeds. The probe checks the process architecture, ABI generation, explicit
cdecl imports, and allocator-paired release of a binary NIP-44 round trip,
including NUL and non-ASCII bytes. It does not exercise signing or relay I/O,
or qualify trimming, signed packaging, or production DLL loading policy.
