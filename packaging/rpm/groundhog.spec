# groundhog.spec: Groundhog and its signer, Grotto, from the nostrc monorepo
# (W30, nostrc-bgq8). Fedora 40+.
#
# Source0 is the archive written by scripts/make-desktop-source-archive.sh:
# it includes the nostrdb and nsync submodules, which GitHub's tag archives
# leave out. To build from a checkout:
#
#   scripts/make-desktop-source-archive.sh 0.15.0-alpha1 ~/rpmbuild/SOURCES
#   rpmbuild -ba packaging/rpm/groundhog.spec
#
# nsync: Fedora has no nsync package (nostrc-dd5y); the copy in third_party/
# is linked statically and declared as bundled. `--with system_nsync` uses a
# packaged one instead.

%global upstream_version 0.15.0-alpha1
%bcond_with system_nsync

Name:           groundhog
Version:        0.15.0
Release:        0.1.alpha1%{?dist}
Summary:        Private messaging on Nostr for GNOME (alpha)
License:        MIT
URL:            https://github.com/chebizarro/nostrc
Source0:        %{url}/releases/download/groundhog-v%{upstream_version}/groundhog-%{upstream_version}.tar.gz

BuildRequires:  cmake >= 3.22
BuildRequires:  pkgconfig(grotto-panels-0) >= 0.1.0
BuildRequires:  ninja-build
BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  pkgconfig
BuildRequires:  python3
BuildRequires:  gettext
BuildRequires:  pkgconfig(glib-2.0) >= 2.76
BuildRequires:  pkgconfig(gtk4) >= 4.14
BuildRequires:  pkgconfig(libadwaita-1) >= 1.5
BuildRequires:  pkgconfig(json-glib-1.0)
BuildRequires:  pkgconfig(libsoup-3.0)
BuildRequires:  pkgconfig(libsecret-1)
BuildRequires:  pkgconfig(sqlcipher)
BuildRequires:  pkgconfig(libxml-2.0)
BuildRequires:  pkgconfig(gstreamer-1.0) >= 1.20
BuildRequires:  pkgconfig(gstreamer-app-1.0)
# Grotto camera pairing (apps/grotto/CMakeLists.txt, Linux only)
BuildRequires:  pkgconfig(gstreamer-video-1.0)
BuildRequires:  pkgconfig(gstreamer-webrtc-1.0) >= 1.20
BuildRequires:  pkgconfig(gstreamer-sdp-1.0) >= 1.20
BuildRequires:  pkgconfig(nice)
BuildRequires:  pkgconfig(zbar)
BuildRequires:  pkgconfig(openssl) >= 3.0
BuildRequires:  pkgconfig(libsecp256k1)
BuildRequires:  pkgconfig(libsodium)
BuildRequires:  pkgconfig(jansson)
BuildRequires:  pkgconfig(libwebsockets)
BuildRequires:  pkgconfig(libcurl)
BuildRequires:  pkgconfig(libqrencode)
BuildRequires:  pkgconfig(gdk-pixbuf-2.0)
BuildRequires:  desktop-file-utils
BuildRequires:  libappstream-glib
BuildRequires:  systemd-rpm-macros
%if %{with system_nsync}
BuildRequires:  nsync-devel
%else
Provides:       bundled(nsync) = 1.29.2
%endif

Requires:       qrencode-libs
Requires:       hicolor-icon-theme
Requires:       gstreamer1-plugins-base
Requires:       gstreamer1-plugins-good
Requires:       gstreamer1-plugins-bad-free
Requires:       libnice-gstreamer1
Recommends:     gnome-keyring
Recommends:     webp-pixbuf-loader
Suggests:       grotto = %{version}-%{release}
Suggests:       tor

%description
Groundhog is a GTK4 and libadwaita messenger for Nostr: private messages
(NIP-17) with one person or a small group, relay groups (NIP-29) and
end-to-end encrypted Marmot groups that interoperate with White Noise.

Messages are kept only on this device, in an encrypted database. Your
private key never enters Groundhog: use Grotto for a local account or pair
a NIP-46 remote signer (phone or bunker). Grotto is not needed for
remote-signer-only accounts. There are no read receipts, typing indicators
or online status, and nothing loads from the web unless you ask.

This is an alpha release.

%package -n grotto
Summary:        Keeps your Nostr keys and signs for your apps
Requires:       grotto-panels >= 0.1.0
Requires:       hicolor-icon-theme
Recommends:     gnome-keyring
%if %{without system_nsync}
Provides:       bundled(nsync) = 1.29.2
%endif

%description -n grotto
Grotto holds your Nostr identities in the system keyring and signs,
encrypts and decrypts for every Nostr app that speaks NIP-55L (local apps
over the session bus, org.nostr.Signer) or NIP-46 (Nostr Connect, remote
apps over relays). One Grotto serves them all, Groundhog included. Each
app is identified, and you approve what it may do; private keys never
leave Grotto.

This package contains the Grotto app (approvals, identities, settings) and
its background service, which starts on demand when an app asks.

Grotto is an alpha release; its interface may change.

%prep
%autosetup -n groundhog-%{upstream_version}

%build
# BUILD_TESTING must stay OFF: a testing build carries a test-only D-Bus
# interface and refuses to install.
# Fedora's cmake macro sets BUILD_SHARED_LIBS=ON; the apps link the in-tree
# core libraries statically (libnostr-json is private); grotto-panels is the
# separately packaged public runtime resolved with GROTTO_USE_SYSTEM_PANELS.
%cmake -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGROTTO_USE_SYSTEM_PANELS=ON \
    -DBUILD_SHARED_LIBS=OFF \
    -DBUILD_GROUNDHOG=ON \
    -DGROUNDHOG_PACKAGE_CHANNEL=rpm \
    -DBUILD_APPS=ON \
    -DBUILD_GNOSTR_APP=OFF \
    -DBUILD_NATIVE_HOST=OFF \
    -DBUILD_SIGNER_TESTS=OFF \
    -DBUILD_RELAYD=OFF \
    -DBUILD_LIBHANAMI=OFF \
    -DSIGNET_ENABLE=OFF \
    -DBUILD_FIPS=OFF \
    -DGROUNDHOG_REQUIRE_CALLS=ON \
    -DBUILD_TESTING=OFF \
    -DBUILD_TESTING_FRAMEWORK=OFF \
%if %{with system_nsync}
    -DNOSTR_USE_SYSTEM_NSYNC=ON
%else
    -DNOSTR_USE_SYSTEM_NSYNC=OFF
%endif
%cmake_build --target gnome/groundhog/all apps/grotto/all

%install
DESTDIR=%{buildroot} cmake --install %{__cmake_builddir}/gnome/groundhog
DESTDIR=%{buildroot} cmake --install %{__cmake_builddir}/apps/grotto
# The build tree installs the user unit under %%{_datadir}/systemd/user
# (where systemd also looks); Fedora keeps units in %%{_userunitdir}.
install -d %{buildroot}%{_userunitdir}
mv %{buildroot}%{_datadir}/systemd/user/grotto-daemon.service %{buildroot}%{_userunitdir}/
# Locale catalogs: Groundhog's and the bundled portable widgets' domains.
%find_lang groundhog
%find_lang nostr-gtk
%find_lang grotto
cat nostr-gtk.lang >> groundhog.lang

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/org.nostr.Groundhog.desktop
desktop-file-validate %{buildroot}%{_datadir}/applications/org.nostr.Grotto.desktop
appstream-util validate-relax --nonet %{buildroot}%{_metainfodir}/org.nostr.Groundhog.metainfo.xml

%files -f groundhog.lang
%license LICENSE gnome/groundhog/data/icons/COPYING
%{_bindir}/groundhog
%dir %{_libdir}/groundhog
%{_libdir}/groundhog/libnostr-json.so.2
%{_libdir}/groundhog/libnostr-gobject-1.0.so.3*
%{_libdir}/groundhog/libnostr-gtk-portable-1.0.so.2*
%{_datadir}/applications/org.nostr.Groundhog.desktop
%{_datadir}/dbus-1/services/org.nostr.Groundhog.service
%{_datadir}/glib-2.0/schemas/org.nostr.Groundhog.gschema.xml
%{_datadir}/icons/hicolor/*/apps/org.nostr.Groundhog.png
%{_datadir}/icons/hicolor/symbolic/apps/org.nostr.Groundhog-symbolic.svg
%{_metainfodir}/org.nostr.Groundhog.metainfo.xml

%files -n grotto -f grotto.lang
%license LICENSE
%{_bindir}/grotto
%{_bindir}/grotto-daemon
%dir %{_libdir}/grotto
%{_libdir}/grotto/libnostr-json.so.2
%{_libdir}/grotto/libnostr-gobject-1.0.so.3*
%{_libdir}/grotto/libnostr-publish.so.0*
%{_datadir}/applications/org.nostr.Grotto.desktop
%{_datadir}/dbus-1/services/org.nostr.Grotto.service
%{_datadir}/dbus-1/services/org.nostr.Signer.service
%{_datadir}/glib-2.0/schemas/org.nostr.Grotto.gschema.xml
%{_datadir}/icons/hicolor/*/apps/org.nostr.Grotto.png
%{_metainfodir}/org.nostr.Grotto.metainfo.xml
%{_userunitdir}/grotto-daemon.service
%dir %{_datadir}/grotto
%{_datadir}/grotto/org.nostr.Grotto-autostart.desktop
%{_datadir}/icons/hicolor/scalable/apps/org.nostr.Grotto-symbolic.svg
%dir %{_datadir}/doc/grotto
%dir %{_datadir}/doc/grotto/examples
%doc %{_datadir}/doc/grotto/examples/*.conf.example

%changelog
* Thu Dec 17 2026 Biz <chebizarro@protonmail.com> - 0.14.0-0.2.alpha2
- Packaging fixes for Debian and Ubuntu; no change to the app.

* Wed Dec 16 2026 Biz <chebizarro@protonmail.com> - 0.14.0-0.1.alpha1
- Preliminary Buzz relay support (Workspaces).
- Upgrade the encrypted account store to schema v16; 0.13.x cannot open it.

* Mon Dec 07 2026 Biz <chebizarro@protonmail.com> - 0.13.1-0.3.alpha3
- Reach relays whose address has no path: messages to other people, issue
  reports and group joins were never sent.

* Sat Dec 05 2026 Biz <chebizarro@protonmail.com> - 0.13.1-0.2.alpha2
- Build with voice and video calls: GStreamer WebRTC and libnice.

* Fri Dec 04 2026 Biz <chebizarro@protonmail.com> - 0.13.1-0.1.alpha1
- NIP-AC voice and video calls (Amethyst/Nospeak compatible), relay
  backpressure and libwebsockets teardown fixes.

* Sat Nov 21 2026 Biz <chebizarro@protonmail.com> - 0.13.1-1
- Integrate relay, group, account and UI correctness fixes.

* Tue Nov 10 2026 Biz <chebizarro@protonmail.com> - 0.13.0-1
- Integrate account social lists, encrypted draft sync, reports, emoji and badges

* Tue Oct 27 2026 Biz <chebizarro@protonmail.com> - 0.12.1-0.8.alpha8
- Release the owned account-signer event ID after Blossom upload validation.

* Thu Oct 15 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.8.alpha8
- The version shown in About and by --version now carries the alpha
  label (0.12.0-alpha8), so testers can report the exact build.
- Allow local network (Preferences > Network, off by default): pictures,
  previews and files may load from addresses on your own network.
- Drag and drop a file or image onto the message entry or the
  conversation to attach it (fixed on macOS); a highlight while hovering
  and an explanation when files cannot be sent there.
- Delete for Me and Delete for Everyone in encrypted and NIP-29 groups;
  deletion requests that arrive before their message are kept; retried
  encrypted-group deletions and reactions.
- Encrypted groups: reactions are not offered after leaving; polls and
  votes are resumed after a restart; unsent chat in an ended group is
  marked Not sent; Remove old invitation keys in Group Invitations.
- NIP-29 groups kept in the account's group list, with Restore Groups.
- One-click start when picking a single contact in New Message.
- Issue form: typed uploads, Upload as my account, maintainer tags,
  Retry as My Account for refused files.
- Quotes and reposts read as text everywhere; tidier card for an
  unavailable note; link-preview text has the short menu.
- Groundhog no longer hangs when the session bus does not answer.
- Even sidebar row padding; bubble-menu focus crash fixed.

* Sun Oct 11 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.7.alpha7
- Shared nostr-gtk components ported from gnostr (Markdown, link cards,
  media viewer, NIP-34 issue form, NIP-21 references, repost/quote card).
- Markdown tables render as tables, also inside code fences; code blocks
  scroll sideways instead of wrapping.
- Link previews: images only for image links, gnostr-style cards,
  approvals remembered for the session.
- NIP-46: one relay connection per session, pipelined requests; waiting
  messages decrypt once the account's signer is ready.
- Encrypted groups: unopenable invitations are explained; Group
  Invitations is a sidebar panel.
- Signal-style sidebar panels for New Message, New Group, Join Group and
  Add Contact; persistent conversation search.
- Message menu with Copy Message, Add Reaction, Delete for Me and Delete
  for Everyone (private conversations); even bubble padding.
- aarch64 release packages, including Arch Linux ARM.

* Sat Oct 10 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.6.alpha6
- Fixes: reactions on every conversation type, full NIP-29 group
  history, "Note to Self" title.
- Much faster conversations: a sliding message window (newest 30, more
  as you scroll, at most 120 in memory) opens long chats in ~40 ms.
- Markdown messages, Nostr references (NIP-21), reposts and quotes
  (NIP-18) with a public-post confirmation, link cards and a media
  viewer that load only when asked, copy message, avatar menu for
  profile pictures.
- Tray menu: open/close window, accounts, launch on login,
  preferences, update, report an issue.
- Opt-in local diagnostics that can be attached to a NIP-34 issue after
  preview; richer issue form.
- AI Agents: setup page and agent activity rows in Marmot chats.
- Translation machinery (catalogs come later), right-to-left text and
  accessibility improvements.

* Thu Oct 08 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.5.alpha5
- Faster conversation opening: about half the time for long histories.
- Polls: your own polls show immediately, options as radio buttons or
  check boxes, votes update results instead of adding bubbles.
- Account switcher with display names and profile pictures; copy
  buttons for your npub in Preferences and the QR dialog.
- Earlier messages button only near the top of the history; consistent
  order of reactions, time and receipt on both sides.

* Thu Oct 08 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.4.alpha4
- Remote signers (NIP-46): pair Amber by scanning a QR code or paste a
  bunker:// link (nsec.app and others); per-account choice of Grotto or a
  remote signer; pairing keys in Secret Service/Keychain; auth_url login
  pages open in the browser; works over Tor. Remote accounts require the
  encrypted message store, so each message needs the phone only once.
- Polls in every conversation type (NIP-17, NIP-29, Marmot) and
  @-mentions with autocomplete.
- Fixes from the alpha 3 test drive: tighter conversation list, reactions
  beside the React button and in Marmot groups, Earlier messages button,
  NIP-29 history, search, relay editing in Preferences, account name and
  picture in Preferences, npub QR codes, inline audio, automatic display
  of encrypted images when enabled.
- Grotto is needed only for Grotto-backed accounts; libqrencode is a new
  dependency.

* Wed Oct 07 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.3.alpha3
- NIP-04 (kind 4) direct messages from older clients shown read-only,
  marked less private; replies stay NIP-17.
- Fixes from the alpha 2 test drive: profile pictures behind redirects
  (Blossom), display names instead of npubs everywhere, own picture
  without a consent prompt, round avatars beside the bubble, emoji
  picker anchored to the react button, message list padding, composer
  attach and voice buttons beside send.

* Wed Oct 07 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.2.alpha2
- Grotto security hardening: CSPRNG IPC auth token, daemon IPC
  authentication and named-pipe framing, secure delete without a shell,
  bounded hardware-wallet (Ledger/HID) reads, delegation and approval
  checks, signal-safe shutdown, locale handling after start-up.
- Groundhog hardening from a static review (store array growth, portal
  lifetime, instance paths, entropy fallback).
- Fixes from the alpha 1 test drive: key import and profile creation in
  the installed Grotto, the daemon replacing itself after an upgrade,
  profile pictures by contact everywhere (WebP too), reactions on the
  bubble's side, sidebar named after the profile, app indicator on
  Ubuntu and KDE, one deb per Debian/Ubuntu release.

* Mon Oct 05 2026 Biz <chebizarro@protonmail.com> - 0.12.0-0.1.alpha1
- First alpha: private messages (NIP-17), relay groups (NIP-29) and Marmot
  encrypted groups, with Grotto as the signer.
