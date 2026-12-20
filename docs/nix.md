# Nix packages

The default overlay exposes `groundhog`, `grotto`, `grotto-daemon` (an
alias for `grotto`), and `nostrc-relay`. The default app remains
`grotto-daemon`.

`packages.<system>.nostrc-relay` is the Linux static-library build used by
metiq relay chat. Use it on `x86_64-linux` or `aarch64-linux`; Darwin is
not supported by this output. It installs the nostrc and bundled nsync
license notices under `share/doc/nostrc-relay/`.

Add a Git flake input to metiq, replacing `<sha>` with a published nostrc
commit containing the package:

```nix
inputs.nostrc.url = "git+https://github.com/chebizarro/nostrc?rev=<sha>&submodules=1";
```

Use the Git input with `submodules=1`, not a GitHub archive input:
the build includes the bundled nsync submodule. Add
`inputs.nostrc.packages.${system}.nostrc-relay` to metiq's `buildInputs`
and `pkg-config` to its `nativeBuildInputs`. With
`-Drelay_chat=enabled`, Meson uses the `nostr`, `nip44`, and `nip59`
pkg-config modules in static mode and finds `libnip19.a` in nostr's
pkg-config `libdir`.

From a Git checkout, build with `nix build '.?submodules=1#nostrc-relay'`.
Run `nix flake check '.?submodules=1'` to compile, link, and run the
installed-library smoke test on Linux.
