# Groundhog

Groundhog is a privacy-first Nostr messenger for GNOME, built with
GTK 4 and libadwaita. It supports NIP-17 private messaging, NIP-29
relay groups, Marmot (MLS) encrypted groups, and one-to-one voice and video
calls (NIP-AC).

## Installing

To install the newest Groundhog release, run:

```sh
curl -fsSL https://raw.githubusercontent.com/chebizarro/nostrc/master/scripts/install-groundhog.sh | sh
```

The script lists the packages and asks before installing. Add `-s -- --yes`
after `sh` to skip the question, or `-s -- --dry-run` to see the packages
without installing anything. It picks the native packages for Ubuntu 24.04
and 26.04, Debian 13, Fedora and Arch Linux on x86_64 or aarch64, checks each
download against the release's `SHA256SUMS`, and installs them with apt, dnf
or pacman. On other systems it installs the Groundhog Flatpak, which does not
include Grotto. Use `--version` to install a specific release such as
`0.13.1-alpha1`, and `--help` for the other options. Every release is an alpha.
Install [Grotto from its own release](../../apps/grotto/README.md) only for
Grotto-backed accounts. Groundhog no longer distributes Grotto or
grotto-panels in its native packages. If an older Groundhog release installed
Grotto at Groundhog’s version, the package manager may consider the standalone
Grotto a downgrade. Select the standalone release explicitly; the Groundhog
installer does not replace or remove an existing Grotto.

On Ubuntu and Debian the package is `groundhog-messenger`; the command is still
`groundhog`. Up to 0.14.0-alpha1 the package was named `groundhog`, like an
unrelated game in the Ubuntu and Debian archives, and system updates could
replace Groundhog with that game. Installing `groundhog-messenger` removes
either one and keeps your Groundhog data. If you put `groundhog` on hold, run
`sudo apt-mark unhold groundhog` first.

## Accounts and signers

An account can use the local Grotto signer (NIP-55L), or a NIP-46 remote
signer such as Amber on a phone or a bunker. To pair a remote signer, scan
Groundhog's `nostrconnect://` QR code with the signer or paste its `bunker://`
link. Grotto is needed only for Grotto-backed accounts; remote-only users do
not need to install it. Groundhog stores the remote connection credential in
Secret Service or Keychain, never in GSettings or the message database.

Remote signing and decrypting contact the chosen signer relays. Those relays
can see connection timing, your IP address unless Tor is enabled, and the
link between the client and signer transport keys. They do not receive your
message plaintext. Groundhog requires a working encrypted SQLCipher store
before a remote account can sign or decrypt; memory-only mode is unavailable
for remote accounts. Previously cached conversations remain readable while
the phone or bunker is offline. New messages and outgoing actions wait for
the signer and may need a retry when it returns.

Before downgrading to an alpha without remote-signer support, select a
Grotto-backed account or read-only mode. Older versions cannot use a
remote-only selection.

## Voice and video calls

Groundhog makes and receives one-to-one voice and video calls with NIP-AC.
Call setup (offer, answer, network candidates, hang-up) travels as ephemeral,
gift-wrapped Nostr events through each person's inbox relays (kind 10050).
The audio and video go directly between the two devices over WebRTC,
encrypted with DTLS-SRTP (Opus audio; VP8 or H.264 video). Calls are designed
to work with the NIP-AC implementations in Amethyst and Nospeak, but testing
with those apps is not finished yet, so expect rough edges.

Start a call with Start Voice Call or Start Video Call in the header of a
private conversation with one person; when a call can't be started, the
button's tooltip says why. Calls from people whose message request you have
not accepted are kept as missed calls without ringing, unless Preferences ›
Calls › Ring for Message Requests is on.

A call is a direct network connection, so the other person, and any STUN or
TURN server you use, learn your IP address. For that reason calls are not
available in Tor mode. Groundhog shares your local network addresses only
when Allow Local Network is on. To hide your IP address from the other
person, enter your own TURN server in Preferences › Calls and turn on Relay
Every Call: every call then goes through that server. The TURN credential is
kept in the Secret Service or Keychain, never in GSettings.

Calls need GStreamer's WebRTC elements (gst-plugins-bad), the libnice
GStreamer plugin, and the Opus and VP8 plugins. A build without them has no
call buttons and no Calls page in Preferences. The release packages include
calls from 0.13.1-alpha2; in 0.13.1-alpha1 only the Arch Linux packages and
the Flatpak did.

More detail: [call signalling](../../docs/groundhog-call-signalling.md),
[media and network policy](tests/media/calls/README.md) and the
[cross-client test runbook](../../docs/groundhog-call-interop-runbook.md).

## Remote content and local networks

Pictures, link previews and files require explicit consent; enabling a Web
Content switch alone fetches nothing. Preferences → Network → Connection →
**Allow local network** is off by default. Turning it on lets pictures,
previews and files (including Blossom downloads and public-only uploads) reach
non-public addresses. Someone can make Groundhog send requests to devices on
your network. Changes apply without restarting; turning it off ends pending
public-only requests. It does not enable automatic loading or relax HTTPS,
.onion or relay URL rules, and does not affect NIP-05 address checks.
In Tor mode it is not applicable: Tor exits refuse private addresses, and the
switch is disabled with an explanation. Explicitly configured Blossom uploads
that already allowed private hosts are unchanged.

## Running multiple instances

A named instance runs Groundhog with fully isolated data, so two
instances on the same machine behave as two separate devices from the
protocol's point of view—each selects a signer identity and has its
own encrypted store, relay lists and MLS state. Both instances may select
the same remote account and use independent NIP-46 sessions. They may share
one Grotto signer and Secret Service under the same user account; this is not
a security boundary against another process running as that user.

### Command line

```sh
groundhog --instance dev2
```

### Environment variable

```sh
GROUNDHOG_INSTANCE=dev2 groundhog
```

### What an instance changes

| Aspect | Default instance | Named instance (`NAME`) |
|---|---|---|
| App id | `org.nostr.Groundhog` | `org.nostr.Groundhog.NAME` |
| XDG dirs | `$XDG_*_HOME` | `$XDG_*_HOME/.groundhog-instances/NAME` |
| GSettings | system backend (dconf) | keyfile backend |
| Encrypted store | `$XDG_DATA_HOME/groundhog/accounts/…` | under the instance's `XDG_DATA_HOME` |
| D-Bus name | `org.nostr.Groundhog` | `org.nostr.Groundhog.NAME` |
| Background autostart | Supported | Disabled: a desktop autostart entry cannot safely restart a named profile |
| Signer | Per-account Grotto or remote NIP-46 signer | The same signer choices; Grotto serves all Grotto-backed instances, while remote accounts use independent sessions. Grotto has no `--instance`. |

Instance names are 1–32 characters, ASCII alphanumeric or underscore,
starting with a letter. Invalid or missing names fail closed; Groundhog
never silently opens the default profile instead. Named instances force the
keyfile GSettings backend even when `GSETTINGS_BACKEND=dconf` is inherited.

### Session bus resilience

If the session bus socket accepts connections but never answers the
D-Bus AUTH handshake (common on macOS where launchd holds the socket and its
dbus-daemon agent cannot start), Groundhog performs a complete D-Bus
connection and AUTH exchange with a 5-second deadline before `gtk_init` or
`g_application_run`. The probe always runs, because GLib finds a session bus
without `DBUS_SESSION_BUS_ADDRESS` too: through `$XDG_RUNTIME_DIR/bus`, or
through `dbus-launch --autolaunch` when `$DISPLAY` is set, which on macOS
(XQuartz sets `DISPLAY`) returns the launchd socket. Only a stalled
connection enters non-unique fallback mode, with the banner: "Grotto and
notifications are unavailable: the session bus isn't responding". Grotto
runs the same probe (`gnome/common/gn-session-bus-probe.c`) before it
registers its application.

## Building

```sh
cmake -S . -B build -G Ninja -DBUILD_GROUNDHOG=ON -DBUILD_FIPS=OFF
ninja -C build
```

Calls are built when the GStreamer WebRTC/SDP (1.20 or later) and libnice
development files are found (`-DGROUNDHOG_ENABLE_CALLS=OFF` leaves them out);
configure prints `Groundhog calls: TRUE` or `FALSE`, and
`-DGROUNDHOG_REQUIRE_CALLS=ON` (set by every package recipe) makes it fail
instead of building without calls. `-DBUILD_FIPS=OFF` skips
the FIPS daemon, which Groundhog does not use and which needs libyaml.

See the top-level README for dependencies.
