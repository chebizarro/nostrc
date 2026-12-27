# Zapstore event fixtures

The JSON objects were extracted verbatim (only the surrounding NIP-01 EVENT
frame was removed) from `wss://relay.zapstore.dev` on 2026-12-27. The offline
test verifies canonical event IDs and signatures before reading them.

- `armada-app`: kind 32267, `#d=buzz.armada.app`.
- `armada-release` and `armada-previous-release`: kind 30063, filtered by
  the app's author and `#i=buzz.armada.app`.
- `armada-asset-0` and `armada-previous-asset`: kind 3063, fetched by
  event IDs from the corresponding releases. Both are Android APKs.
- `legacy-asset`: kind 1063, `#f=android-arm64-v8a`.

The relay returned no Linux Armada asset or CLI fixture from the indexer key
`78ce6faa72264387284e647ba6938995735ec8c7d5c5a65737e55130f026307d`
for the queried Linux, macOS and Windows platforms or the author + jq search.
Linux MIME extensions and cross-key attribution are tested with synthetic
objects, not represented as captured events.
