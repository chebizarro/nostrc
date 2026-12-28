"""Exercise the production launchers and observe the real approval UI's role."""
import os
import re
from pathlib import Path
import subprocess
import sys

from gi.repository import Gio, GLib

BUS = "org.freedesktop.DBus"
BUS_PATH = "/org/freedesktop/DBus"
CONTROL_PATH = "/org/nostr/signer/grotto"
CONTROL_IFACE = "org.nostr.Grotto.Control1"
SIGNER = "org.nostr.Signer"
GROTTO = "org.nostr.Grotto"


def dbus(connection, method, signature, args):
    return connection.call_sync(
        BUS, BUS_PATH, BUS, method, GLib.Variant(signature, args),
        None, Gio.DBusCallFlags.NONE, 5000, None,
    ).unpack()[0]


def verify_mount(bus, signer, approver):
    for name, unique in [(SIGNER, signer), (GROTTO, approver)]:
        assert dbus(bus, "GetNameOwner", "(s)", (name,)) == unique, name
    daemon_pid = dbus(bus, "GetConnectionUnixProcessID", "(s)", (signer,))
    grotto_pid = dbus(bus, "GetConnectionUnixProcessID", "(s)", (approver,))
    daemon = Path(os.readlink(f"/proc/{daemon_pid}/exe"))
    grotto = Path(os.readlink(f"/proc/{grotto_pid}/exe"))
    assert daemon.name == "grotto-daemon" and grotto.name == "grotto"
    assert daemon.parent == grotto.parent and grotto.parent.parts[-2:] == ("usr", "bin")
    assert os.statvfs(grotto).f_flag & os.ST_RDONLY, f"Not a read-only mount: {grotto}"
    for path in (daemon, grotto, grotto.parent):
        stat = path.stat()
        assert not path.is_symlink() and stat.st_uid == stat.st_gid == 0, path
        assert stat.st_mode & 0o022 == 0, path
    print(f"PASS mounted sibling approval UI recognized by {daemon}", flush=True)

    # Reuse the exact deployed media environment, with host plugin directories
    # disabled, for the existing two-peer Opus/VP8 media fixture.
    env = dict(
        entry.split("=", 1)
        for entry in Path(f"/proc/{grotto_pid}/environ").read_bytes().decode().split("\0")
        if entry
    )
    appdir = grotto.parents[2]
    assert env["GST_PLUGIN_SYSTEM_PATH_1_0"] == str(appdir / "usr/lib/gstreamer-1.0")
    assert env["GST_PLUGIN_SCANNER_1_0"] == str(appdir / "usr/libexec/gst-plugin-scanner")
    assert not env.get("GST_PLUGIN_PATH") and not env.get("GST_PLUGIN_PATH_1_0")
    return appdir, env


def check_media(appdir, env, tests):
    loopback = tests / "test-groundhog-call-loopback"
    media = tests / "test-groundhog-call-media"
    plugins = Path(env["GST_PLUGIN_SYSTEM_PATH_1_0"])
    media_library = re.compile(r"^\s*(lib(?:gst\S*|nice|srtp2|vpx|opus)\.so\S*) => (\S+)", re.M)
    for target in [appdir / "usr/bin/groundhog", Path(env["GST_PLUGIN_SCANNER_1_0"]),
                   loopback, media, *plugins.glob("*.so")]:
        links = subprocess.check_output(["ldd", str(target)], env=env, text=True, timeout=10)
        assert "not found" not in links, f"{target}: {links}"
        for name, path in media_library.findall(links):
            assert Path(path).resolve().is_relative_to(appdir), f"{target}: host {name}: {path}"

    subprocess.run([loopback], env=env, check=True, timeout=55)
    subprocess.run([media, "-p", "/call-media/video-establish"],
                   env=env, check=True, timeout=55)


def check_signer_and_calls(image, tests):
    bus = Gio.bus_get_sync(Gio.BusType.SESSION)
    flags = (Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
             Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION)
    monitor = Gio.DBusConnection.new_for_address_sync(
        os.environ["DBUS_SESSION_BUS_ADDRESS"], flags, None, None
    )
    loop = GLib.MainLoop()
    requests = set()
    roles = []

    def observe(message):
        body = message.get_body()
        if (message.get_message_type() == Gio.DBusMessageType.METHOD_CALL
                and message.get_path() == CONTROL_PATH
                and message.get_interface() == CONTROL_IFACE
                and message.get_member() == "GetStatus"):
            requests.add((message.get_sender(), message.get_serial()))
        elif (message.get_message_type() == Gio.DBusMessageType.METHOD_RETURN
              and (message.get_destination(), message.get_reply_serial()) in requests
              and body is not None and body.get_type_string() == "(a{sv})"):
            if body.unpack()[0].get("management-role") == "approver":
                roles.append((message.get_sender(), message.get_destination()))
                loop.quit()
        return GLib.SOURCE_REMOVE

    monitor_name = monitor.get_unique_name()

    def incoming(_connection, message, received, *_):
        if not received:
            return message
        if (message.get_destination() == monitor_name
                and message.get_message_type() in (Gio.DBusMessageType.METHOD_RETURN,
                                                   Gio.DBusMessageType.ERROR)):
            return message  # Complete our own BecomeMonitor call.
        GLib.idle_add(observe, message)
        # Consume the observed message. Ordinary GDBus dispatch would try to
        # reply UnknownMethod to observed calls, which disconnects a monitor.
        return None

    subscription = monitor.add_filter(incoming)
    monitor.call_sync(
        BUS, BUS_PATH, BUS + ".Monitoring", "BecomeMonitor",
        GLib.Variant("(asu)", ([], 0)), None, Gio.DBusCallFlags.NONE, 5000, None,
    )
    with subprocess.Popen([image, "--with-signer"]) as app:
        try:
            deadline = GLib.timeout_add_seconds(35, loop.quit)
            loop.run()
            if not roles:
                raise RuntimeError(f"No approver status from Grotto (AppImage status: {app.poll()})")
            GLib.source_remove(deadline)
            appdir, env = verify_mount(bus, *roles[0])

            # The harness itself is an ordinary same-uid client, not an approver.
            try:
                bus.call_sync(SIGNER, CONTROL_PATH, CONTROL_IFACE, "ListRequests",
                              None, None, Gio.DBusCallFlags.NONE, 5000, None)
            except GLib.Error as error:
                assert Gio.DBusError.get_remote_error(error) == \
                    "org.nostr.Grotto.Control1.Error.NotAuthorized", error
            else:
                raise AssertionError("Non-approver was allowed to list requests")
            print("PASS unrelated same-UID client denied approver access", flush=True)
            check_media(appdir, env, tests)
        finally:
            monitor.remove_filter(subscription)
            if app.poll() is None:
                app.terminate()
                app.wait(timeout=15)


if __name__ == "__main__":
    image, tests = sys.argv[1:]
    subprocess.run([image, "--smoke"], check=True, timeout=30)
    print("PASS Groundhog --smoke from AppImage", flush=True)
    check_signer_and_calls(image, Path(tests))
