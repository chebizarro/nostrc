# ST-4: installed Groundhog runtime acceptance

The Flatpak bundles SQLCipher under `/app/lib`. Its build checks the installed
ELF's first `DT_NEEDED`, but that is not the shipped-runtime loader test.

For each Flatpak and native Linux package variant the release maintainer
ships:

1. Install the candidate in a disposable Linux environment. Record artifact
   checksum, architecture, and runtime version. Use `readelf -d` on the
   installed executable (or the executable extracted from the identical
   artifact) and confirm that its first `NEEDED` is `libsqlcipher.so.*`.
2. Build `test-groundhog-store-sqlite` from the same source in the matching
   SDK/build environment. Run the test binary **in the installed runtime**,
   not in the SDK, setting `GH_ST4_INSTALLED_GROUNDHOG` to the absolute
   installed path. The test binary and its test-only dependencies must be
   outside the package; do not supply alternative SQLCipher or SQLite
   libraries. For Flatpak, expose only the test fixture directory, e.g.:

   ```sh
   flatpak run --filesystem="$fixture_dir:ro" \
       --env=GH_ST4_INSTALLED_GROUNDHOG=/app/bin/groundhog \
       --command="$fixture_dir/test-groundhog-store-sqlite" org.nostr.Groundhog --verbose
   ```

3. Save the ST-4 output: encrypted store round trip; installed binary's global
   scope and all `sqlite3_*` bindings resolving to SQLCipher; libsoup preload
   stays shadowed; plain SQLite preload is refused. A skip or inability to
   run inside the target runtime is not qualification. Do not ship a build
   that fails this check without resolving the store backend per charter D1.
