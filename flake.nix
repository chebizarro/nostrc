{
  description = "nostrc monorepo: Groundhog (private Nostr messaging), Grotto (signer)";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-25.05";
    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs = { self, nixpkgs, flake-utils }:
    # All packages (including the desktop apps) currently support Linux only.
    flake-utils.lib.eachSystem [ "x86_64-linux" "aarch64-linux" ] (system:
      let
        pkgs = import nixpkgs { inherit system; };
        # The desktop apps (W30, nostrc-csrz). Both link the in-tree
        # libraries statically and install only their own files; BUILD_TESTING
        # must stay OFF (a testing build refuses to install). From a git
        # checkout build with `nix build '.?submodules=1#groundhog'`: the
        # nostrdb and nsync submodules are part of the source.
        desktopVersion = "0.15.0-alpha1";
        desktopCmakeFlags = [
          "-DCMAKE_BUILD_TYPE=RelWithDebInfo"
          "-DCMAKE_INSTALL_LIBDIR=lib"
          "-DBUILD_GROUNDHOG=ON"
          "-DBUILD_APPS=ON"
          "-DBUILD_GNOSTR_APP=OFF"
          "-DBUILD_NATIVE_HOST=OFF"
          "-DBUILD_SIGNER_TESTS=OFF"
          "-DBUILD_RELAYD=OFF"
          "-DBUILD_LIBHANAMI=OFF"
          "-DSIGNET_ENABLE=OFF"
          "-DBUILD_FIPS=OFF"
          "-DGROUNDHOG_REQUIRE_CALLS=ON"
          "-DBUILD_TESTING=OFF"
          "-DBUILD_TESTING_FRAMEWORK=OFF"
          "-DNOSTR_USE_SYSTEM_NSYNC=ON"
        ];
        # gettext: xgettext/msgfmt build the locale catalogs (nostrc-gofet.10).
        desktopNativeBuildInputs = with pkgs; [ cmake ninja pkg-config python3 glib gettext wrapGAppsHook4 ];
        desktopBuildInputs = with pkgs; [
          glib gtk4 libadwaita json-glib libsoup_3 libsecret sqlcipher libxml2
          libsysprof-capture # glib-2.0.pc requires sysprof-capture-4
          gst_all_1.gstreamer gst_all_1.gst-plugins-base gst_all_1.gst-plugins-good
          gst_all_1.gst-plugins-bad libnice # calls: webrtcbin, nicesrc/nicesink
          openssl secp256k1 libsodium jansson libwebsockets nsync curl
          qrencode # Groundhog's NIP-46 pairing QR and Grotto's own QR UI
          gdk-pixbuf zbar
        ];
      in {
        packages = {
          groundhog = pkgs.stdenv.mkDerivation {
            pname = "groundhog";
            version = desktopVersion;
            src = ./.;
            nativeBuildInputs = desktopNativeBuildInputs;
            buildInputs = desktopBuildInputs;
            cmakeFlags = desktopCmakeFlags ++ [ "-DGROUNDHOG_PACKAGE_CHANNEL=nix" ];
            ninjaFlags = [ "gnome/groundhog/all" ];
            doCheck = false;
            installPhase = ''
              runHook preInstall
              cmake --install gnome/groundhog
              # The locale machinery must ship (alpha 6 release blocker).
              test -f "$out/share/locale/en@pseudo/LC_MESSAGES/groundhog.mo"
              runHook postInstall
            '';
            meta = with pkgs.lib; {
              description = "Private Nostr messaging with local Grotto or NIP-46 remote signers (alpha)";
              homepage = "https://github.com/chebizarro/nostrc";
              license = licenses.mit;
              mainProgram = "groundhog";
              platforms = platforms.linux;
            };
          };
          grotto = pkgs.stdenv.mkDerivation {
            pname = "grotto";
            version = "0.1.3-alpha1";
            src = ./.;
            nativeBuildInputs = desktopNativeBuildInputs;
            buildInputs = desktopBuildInputs;
            # wrapGAppsHook renames the ELF; attest the actual executable,
            # never the shell wrapper. Installed acceptance must verify this.
            cmakeFlags = desktopCmakeFlags ++ [
              "-DNIP55L_APPROVAL_UI_PATHS=${builtins.placeholder "out"}/bin/.grotto-wrapped"
            ];
            ninjaFlags = [ "apps/grotto/all" ];
            doCheck = false;
            installPhase = ''
              runHook preInstall
              cmake --install apps/grotto
              substituteInPlace "$out/share/systemd/user/grotto-daemon.service" \
                "$out/share/doc/grotto/examples/"*.conf.example \
                --replace-fail /usr/bin/grotto-daemon "$out/bin/grotto-daemon"
              runHook postInstall
            '';
            meta = with pkgs.lib; {
              description = "Keeps your Nostr keys and signs for your apps";
              homepage = "https://github.com/chebizarro/nostrc";
              license = licenses.mit;
              mainProgram = "grotto";
              platforms = platforms.linux;
            };
          };
          nostrc-relay = pkgs.stdenv.mkDerivation {
            pname = "nostrc-relay";
            version = "2.6.0";
            src = ./.;
            nativeBuildInputs = with pkgs; [ cmake ninja pkg-config python3 ];
            propagatedBuildInputs = with pkgs; [
              curl glib jansson libsodium libsysprof-capture libwebsockets openssl secp256k1
            ];
            cmakeBuildType = "Release";
            cmakeFlags = [
              "-DCMAKE_INSTALL_LIBDIR=lib"
              "-DCMAKE_INSTALL_INCLUDEDIR=include"
              "-DCMAKE_POLICY_VERSION_MINIMUM=3.10"
              "-DBUILD_SHARED_LIBS=OFF"
              "-DNOSTR_USE_SYSTEM_NSYNC=OFF"
            ] ++ map (option: "-D${option}=OFF") [
              "BUILD_TESTING" "BUILD_NOSTR_GTK" "BUILD_NOSTR_GOBJECT"
              "BUILD_APPS" "BUILD_RELAYD" "SIGNET_ENABLE" "WITH_NOSTRDB"
              "BUILD_FIPS" "BUILD_LIBHANAMI" "BUILD_LIBMARMOT"
              "BUILD_MARMOT_GOBJECT" "BUILD_LIBBLOSSOM" "BUILD_LIBVAULT"
              "BUILD_LIBPORTHOME"
            ];
            postInstall = ''
              install -Dm644 "$src/LICENSE" "$out/share/doc/nostrc-relay/LICENSE"
              install -Dm644 "$src/third_party/nsync/LICENSE" "$out/share/doc/nostrc-relay/nsync-LICENSE"
            '';
            meta = with pkgs.lib; {
              description = "Static nostrc libraries for metiq relay chat";
              license = with licenses; [ mit asl20 ];
              platforms = platforms.linux;
            };
          };
          # The native signer is one GUI+daemon output, also for headless use.
          grotto-daemon = self.packages.${system}.grotto;
        };
        checks = {
          nostrc-relay = pkgs.stdenv.mkDerivation {
            name = "nostrc-relay-pkg-config-check";
            dontUnpack = true;
            nativeBuildInputs = [ pkgs.pkg-config ];
            buildInputs = [ self.packages.${system}.nostrc-relay ];
            buildPhase = ''
              runHook preBuild
              pkg-config --atleast-version=2.5.2 nostr
              cat > smoke.c <<'EOF'
              #include <stdlib.h>
              #include <nostr-event.h>
              #include <nostr/nip19/nip19.h>
              #include <nostr/nip44/nip44.h>
              #include <nostr/nip59/nip59.h>

              int main(void) {
                  NostrEvent *event = nostr_event_new();
                  if (!event) return 1;
                  nostr_event_free(event);
                  uint8_t key[32] = {0}, peer[32] = {0}, conversation[32];
                  char *npub = NULL;
                  int64_t timestamp;
                  if (nostr_nip19_encode_npub(peer, &npub) != 0) return 1;
                  free(npub);
                  (void)nostr_nip44_convkey(key, peer, conversation);
                  return nostr_nip59_randomize_timestamp(100, 1, &timestamp) != 0;
              }
              EOF
              $CC smoke.c -o smoke -L"$(pkg-config --variable=libdir nostr)" -lnip19 \
                $(pkg-config --static --cflags --libs nip59 nip44 nostr)
              ./smoke
              runHook postBuild
            '';
            installPhase = "touch $out";
          };
        };
        defaultPackage = self.packages.${system}.grotto-daemon;

        apps.default = {
          type = "app";
          program = "${self.packages.${system}.grotto-daemon}/bin/grotto-daemon";
        };
      }) // {
        overlays.default = final: prev: {
          nostrc-relay = self.packages.${final.system}.nostrc-relay;
          groundhog = self.packages.${final.system}.groundhog;
          grotto = self.packages.${final.system}.grotto;
          grotto-daemon = self.packages.${final.system}.grotto-daemon;
        };
      };
}
